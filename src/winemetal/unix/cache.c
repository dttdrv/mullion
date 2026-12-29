#import <Foundation/Foundation.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "sqlite3.h"
#define WINEMETAL_API
#include "../winemetal_thunks.h"

@interface CacheReader : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (dispatch_data_t)get:(NSData *)key NS_RETURNS_RETAINED;
@end

@interface CacheWriter : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (void)set:(NSData *)key value:(dispatch_data_t)value;
@end

// a connection to the store with the lookup prepared on it. connections are opened without SQLite's own mutexes, so
// each is used by one thread at a time
struct reader_connection {
  sqlite3 *db;
  sqlite3_stmt *stmt;
};

// how many connections a reader keeps open between lookups: those of more threads than that looking up at once are
// opened and closed around their lookups
enum { kReaderConnections = 8, kBusyTimeoutMs = 100 };

@interface CacheReader () {
  NSString *_dbPath;
  NSString *_sqlGet;
  int _directory_fd;
  // the connections no lookup is using. a lookup takes one, or opens another when all are taken, so the lookups of
  // different threads do not wait for each other
  os_unfair_lock _lock;
  struct reader_connection _idle[kReaderConnections];
  unsigned _idle_count;
}
@end

static bool
reader_open(NSString *path, NSString *sql, struct reader_connection *connection) {
  connection->db = NULL;
  connection->stmt = NULL;
  if (sqlite3_open_v2([path fileSystemRepresentation], &connection->db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) !=
      SQLITE_OK) {
    NSLog(@"[CacheReader] Failed to open DB: %s", sqlite3_errmsg(connection->db));
    sqlite3_close(connection->db);
    return false;
  }
  sqlite3_busy_timeout(connection->db, kBusyTimeoutMs);
  if (sqlite3_prepare_v2(connection->db, sql.UTF8String, -1, &connection->stmt, NULL) != SQLITE_OK) {
    NSLog(@"[CacheReader] Failed to prepare SELECT: %s", sqlite3_errmsg(connection->db));
    sqlite3_close(connection->db);
    return false;
  }
  return true;
}

static void
reader_close(struct reader_connection connection) {
  sqlite3_finalize(connection.stmt);
  sqlite3_close(connection.db);
}

// MULLION_CACHE_ROOT moves the caches and archives of every program to one disk. It must be an absolute path without
// control characters or "." / ".." components; an invalid value is reported and ignored.
static const char *
cache_root(void) {
  const char *given = getenv("MULLION_CACHE_ROOT");
  if (!given)
    return NULL;
  if (!*given)
    return NULL;
  size_t length = strlen(given);
  bool valid = given[0] == '/' && length < PATH_MAX;
  for (size_t i = 0; valid && i < length; i++)
    valid = (unsigned char)given[i] >= 0x20 && (unsigned char)given[i] != 0x7f;
  for (const char *at = given; valid && *at;) {
    while (*at == '/')
      at++;
    const char *start = at;
    while (*at && *at != '/')
      at++;
    size_t part = (size_t)(at - start);
    if ((part == 1 && start[0] == '.') || (part == 2 && start[0] == '.' && start[1] == '.'))
      valid = false;
  }
  if (!valid) {
    NSLog(@"[Cache] Ignoring invalid MULLION_CACHE_ROOT: %s", given);
    return NULL;
  }
  return given;
}

NSString *
resolve_cache_dir(NSString *path, bool path_is_file) {
  if (![path hasPrefix:@"/"]) {
    // confstr does not follow HOME or TMPDIR. Resolve the default shader store, archives and
    // framework cache under the same optional root, keeping each program's own subdirectory.
    char buf[PATH_MAX];
    const char *root = cache_root();
    if (!root) {
      size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));
      if (!len || len > sizeof(buf))
        return nil;
      root = buf;
    }
    NSString *base = [NSString stringWithUTF8String:root];
    path = [base stringByAppendingPathComponent:path];
  }
  NSString *directory = path_is_file ? [path stringByDeletingLastPathComponent] : path;
  NSError *error = nil;
  if (![[NSFileManager defaultManager] createDirectoryAtPath:directory
                                   withIntermediateDirectories:YES
                                                    attributes:nil
                                                         error:&error])
    NSLog(@"[Cache] Failed to create cache directory %@: %@", directory, error);
  return path;
}

// what one converter version stored is a file of its own beside the name asked for: "shaders.db" at version 7 is
// "shaders.v7.db"
static NSString *
versioned(NSString *path, uint64_t version) {
  return [[[path stringByDeletingPathExtension] stringByAppendingFormat:@".v%llu", version]
      stringByAppendingPathExtension:path.pathExtension];
}

// the version a cache file's name gives right after its stem ("v130" of "shaders_400.v130.db" after "shaders_400."),
// 0 for one from before versions (the stem's name itself)
static uint64_t
name_version(NSString *name, NSString *stem) {
  const char *rest = [name UTF8String] + [stem lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
  return rest[0] == 'v' ? strtoull(rest + 1, NULL, 10) : 0;
}

// no version reads what another stored, so a store that kept each grew by a whole version's conversions at every new
// one: the files beside `stem` whose names start as its does and not as `kept`'s go, those of older versions. a newer
// version's stay: two runtimes of different Mullions can share a game's cache (MetalSharp's FEX and x86_64 builds),
// and the older one would otherwise remove the newer one's at every switch between them. `archives`, when given,
// takes the numbers and sizes of `kept`'s archive files
static void
remove_other_versions(NSString *stem, NSString *kept, NSMutableData *archives) {
  NSString *directory = [stem stringByDeletingLastPathComponent];
  NSString *stem_name = [stem lastPathComponent], *kept_name = [kept lastPathComponent];
  uint64_t version = name_version(kept_name, stem_name);
  NSUInteger prefix = [kept_name lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
  int fd = archives ? open(directory.fileSystemRepresentation, O_SEARCH | O_CLOEXEC) : -1;
  for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:directory error:nil]) {
    if ([name hasPrefix:kept_name]) {
      if (!archives)
        continue;
      const char *filename = name.UTF8String;
      const char *digits = filename + prefix;
      if (*digits < '0' || *digits > '9' || (*digits == '0' && digits[1] != '.'))
        continue;
      char *end;
      errno = 0;
      uint64_t file = strtoull(digits, &end, 10);
      if (!errno && !strcmp(end, ".metallib")) {
        struct stat st;
        struct WMTArchiveFile entry = {file, 0};
        if (fd >= 0 && !fstatat(fd, filename, &st, 0) && st.st_size > 0)
          entry.bytes = st.st_size;
        [archives appendBytes:&entry length:sizeof(entry)];
      }
    } else if ([name hasPrefix:stem_name] && name_version(name, stem_name) < version) {
      unlink([[directory stringByAppendingPathComponent:name] fileSystemRepresentation]);
    }
  }
  if (fd >= 0)
    close(fd);
}

// an open database and a new one at the same path would share their WAL. only a writer starting alone
// can remove old versions. hold the directory shared until SQLite closes its last connection.
static int
hold_directory(NSString *path, NSString *kept) {
  NSString *directory = [path stringByDeletingLastPathComponent];
  int fd = open(directory.fileSystemRepresentation, O_SEARCH | O_CLOEXEC);
  if (fd < 0) {
    NSLog(@"[Cache] Failed to open %@: %s", directory, strerror(errno));
    return -1;
  }
  if (kept && !flock(fd, LOCK_EX | LOCK_NB))
    remove_other_versions([[path stringByDeletingPathExtension] stringByAppendingString:@"."], kept, nil);
  while (flock(fd, LOCK_SH)) {
    if (errno == EINTR)
      continue;
    NSLog(@"[Cache] Failed to lock %@: %s", directory, strerror(errno));
    close(fd);
    return -1;
  }
  return fd;
}

// one batch writing and one collecting need no extra index. when archives or other writers seal more
// batches before the queue catches up, keep the newest one for each pending key.
typedef NSMutableDictionary<NSData *, id> WriteBatch;
typedef NSMutableDictionary<NSData *, WriteBatch *> PendingWrites;
static os_unfair_lock enqueue_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableArray<NSArray *> *unwritten;
static NSMutableDictionary<NSString *, PendingWrites *> *backlog;

// whether a write of `key` is still queued, and its value, retained, or nil for a removal: a shader asked for again
// just after its conversion is not converted twice
static bool
find_unwritten(NSString *path, NSData *key, dispatch_data_t *value) {
  os_unfair_lock_lock(&enqueue_lock);
  WriteBatch *latest = backlog ? backlog[path][key] : nil;
  id found = latest[key];
  for (NSUInteger i = unwritten.count; i-- && !found;)
    if ([unwritten[i][0] isEqualToString:path])
      found = unwritten[i][1][key];
  if (found && found != [NSNull null])
    *value = (dispatch_data_t)[found retain];
  os_unfair_lock_unlock(&enqueue_lock);
  return found;
}

@implementation CacheReader

- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version {
  if ((self = [super init])) {
    _directory_fd = -1;
    _lock = OS_UNFAIR_LOCK_INIT;
    NSString *dbPath = resolve_cache_dir(path, true);
    if (!dbPath) {
      NSLog(@"[CacheReader] Failed to resolve cache path");
      [self release];
      return nil;
    }
    _dbPath = [versioned(dbPath, version) copy];
    _sqlGet = [[NSString alloc] initWithFormat:@"SELECT value FROM cache_%llu WHERE key = ?;", version];
    // the first connection tells whether the store can be read at all
    _directory_fd = hold_directory(dbPath, nil);
    if (_directory_fd < 0 || !reader_open(_dbPath, _sqlGet, &_idle[0])) {
      [self release];
      return nil;
    }
    _idle_count = 1;
  }
  return self;
}

- (dispatch_data_t)get:(NSData *)key NS_RETURNS_RETAINED {
  dispatch_data_t result = nil;
  if (find_unwritten(_dbPath, key, &result))
    return result;
  struct reader_connection connection;
  os_unfair_lock_lock(&_lock);
  bool taken = _idle_count > 0;
  if (taken)
    connection = _idle[--_idle_count];
  os_unfair_lock_unlock(&_lock);
  if (!taken && !reader_open(_dbPath, _sqlGet, &connection))
    return nil;

  int rc = sqlite3_bind_blob64(connection.stmt, 1, key.bytes, key.length, SQLITE_STATIC);
  if (rc == SQLITE_OK)
    rc = sqlite3_step(connection.stmt);
  if (rc == SQLITE_ROW) {
    // the value is SQLite's until the statement is reset, and the caller keeps it for as long as the function made
    // of it lives: it is copied out, and the connection given back
    const void *blob = sqlite3_column_blob(connection.stmt, 0);
    if (!blob && sqlite3_errcode(connection.db) == SQLITE_NOMEM)
      rc = SQLITE_NOMEM;
    else if (!blob)
      result = dispatch_data_create("", 0, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    else
      result = dispatch_data_create(blob, sqlite3_column_bytes(connection.stmt, 0), nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  }
  if (rc != SQLITE_ROW && rc != SQLITE_DONE)
    NSLog(@"[CacheReader] Lookup failed (%d): %s", rc, sqlite3_errmsg(connection.db));
  // the reset ends the read, so the next lookup on the connection sees what was written since
  sqlite3_reset(connection.stmt);
  sqlite3_clear_bindings(connection.stmt);

  os_unfair_lock_lock(&_lock);
  bool kept = _idle_count < kReaderConnections;
  if (kept)
    _idle[_idle_count++] = connection;
  os_unfair_lock_unlock(&_lock);
  if (!kept)
    reader_close(connection);
  return result;
}

- (void)dealloc {
  for (unsigned i = 0; i < _idle_count; i++)
    reader_close(_idle[i]);
  if (_directory_fd >= 0)
    close(_directory_fd);
  [_dbPath release];
  [_sqlGet release];
  [super dealloc];
}

@end

@interface CacheWriter () {
  NSString *_dbPath;
  sqlite3 *_db;
  sqlite3_stmt *_stmt, *_delete_stmt, *_archive_stmt;
  uint64_t _version;
  int _lock_fd, _directory_fd;
}
- (void)writeBatch:(NSDictionary *)batch;
@end

static _Atomic(dispatch_queue_t) write_queue;
static atomic_bool detached;
// only the last queued block can absorb more writes. the block owns both references.
static CacheWriter *tail_writer;
static WriteBatch *tail_batch;

// a process that ends in order writes what it still has queued; one that is killed loses that, and converts it again
static void
finish_writes(void) {
  dispatch_queue_t queue = atomic_load_explicit(&write_queue, memory_order_acquire);
  if (queue && !atomic_load_explicit(&detached, memory_order_acquire))
    dispatch_sync(queue, ^{
    });
}

// The last PE thread may outlive its writers: their blocks own all their inputs, run only native code and close
// the final SQLite connection, which can checkpoint a WAL. A different process can hold the store lock, so bound
// the wait during process detach and do not wait again at Unix exit. Native clients still drain through atexit.
int
_CacheWriter_finish(void *obj) {
  // At process termination only the last PE thread can call us. Ignore any later attempts to submit work
  // from its remaining detach handlers, including when no writer has started yet.
  if (atomic_exchange_explicit(&detached, true, memory_order_acq_rel))
    return 0;
  dispatch_queue_t queue = atomic_load_explicit(&write_queue, memory_order_acquire);
  if (!queue)
    return 0;
  dispatch_group_t done = dispatch_group_create();
  dispatch_group_async(done, queue, ^{
  });
  long pending = dispatch_group_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
  dispatch_release(done);
  // Logging under the loader lock can itself block on a stopped thread or a full pipe.
  return pending ? 0x102 /* STATUS_TIMEOUT */ : 0;
}

// the queue every writer's writes go through, one after another in the order they were asked for, so that the thread
// that converted a shader does not wait for the store
static dispatch_queue_t
writes(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dispatch_queue_t queue = dispatch_queue_create(
        "mullion.shader-cache.writes", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)
    );
    atomic_store_explicit(&write_queue, queue, memory_order_release);
    atexit(finish_writes);
  });
  return atomic_load_explicit(&write_queue, memory_order_acquire);
}

static NSMutableData *
new_store_key(const void *bytes, uint64_t length) {
  NSMutableData *key = [[NSMutableData alloc] initWithBytes:&length length:sizeof(length)];
  [key appendBytes:bytes length:length];
  // airconv reads the Unix environment, which Windows environment changes do not update
  const char *skip = (getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP"));
  if (skip)
    [key appendBytes:skip length:strlen(skip)];
  return key;
}

@implementation CacheWriter

- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version {
  if ((self = [super init])) {
    _lock_fd = _directory_fd = -1;
    _version = version;
    NSString *dbPath = resolve_cache_dir(path, true);
    if (!dbPath) {
      NSLog(@"[CacheReader] Failed to resolve cache path");
      [self release];
      return nil;
    }

    _dbPath = [versioned(dbPath, version) copy];
    _directory_fd = hold_directory(dbPath, _dbPath);
    if (_directory_fd < 0) {
      [self release];
      return nil;
    }
    dbPath = _dbPath;
    NSString *lockPath = [dbPath stringByAppendingString:@"-lock"];
    _lock_fd = open([lockPath fileSystemRepresentation], O_RDWR | O_CREAT, 0666);
    if (_lock_fd < 0) {
      NSLog(@"[CacheWriter] Failed to open file for locking %@", lockPath);
      [self release];
      return nil;
    }
    while (flock(_lock_fd, LOCK_EX)) {
      if (errno == EINTR)
        continue;
      NSLog(@"[CacheWriter] Failed to lock DB: %s", strerror(errno));
      [self release];
      return nil;
    }

    if (sqlite3_open_v2(
            [dbPath fileSystemRepresentation], &_db, //
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL
        ) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to open DB: %s", sqlite3_errmsg(_db));
      [self release];
      return nil;
    }

    sqlite3_busy_timeout(_db, kBusyTimeoutMs);
    sqlite3_stmt *mode = NULL;
    int rc = sqlite3_prepare_v2(_db, "PRAGMA journal_mode=WAL;", -1, &mode, NULL);
    if (rc == SQLITE_OK)
      rc = sqlite3_step(mode);
    const char *journal = rc == SQLITE_ROW ? (const char *)sqlite3_column_text(mode, 0) : NULL;
    bool wal = journal && sqlite3_stricmp(journal, "wal") == 0;
    if (!wal)
      NSLog(@"[CacheWriter] Failed to enable WAL: %s", journal ? journal : sqlite3_errmsg(_db));
    sqlite3_finalize(mode);
    if (!wal) {
      [self release];
      return nil;
    }
    if (sqlite3_exec(_db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to set synchronous=NORMAL: %s", sqlite3_errmsg(_db));
      [self release];
      return nil;
    }

    NSString *tableName = [NSString stringWithFormat:@"cache_%llu", version];
    NSString *sqlCreate = [NSString stringWithFormat:@"CREATE TABLE IF NOT EXISTS %@ ("
                                                      "key BLOB PRIMARY KEY, "
                                                      "value BLOB NOT NULL);",
                                                     tableName];

    char *errMsg = NULL;
    if (sqlite3_exec(_db, sqlCreate.UTF8String, NULL, NULL, &errMsg) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to create table: %s", errMsg);
      sqlite3_free(errMsg);
    }

    flock(_lock_fd, LOCK_UN);

    NSString *sqlSet = [NSString stringWithFormat:@"INSERT OR REPLACE INTO %@ (key, value) VALUES (?, ?);", tableName];
    NSString *sqlDelete = [NSString stringWithFormat:@"DELETE FROM %@ WHERE key = ?;", tableName];
    if (sqlite3_prepare_v2(_db, sqlSet.UTF8String, -1, &_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(_db, sqlDelete.UTF8String, -1, &_delete_stmt, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to prepare write: %s", sqlite3_errmsg(_db));
      [self release];
      return nil;
    }
  }
  return self;
}

- (void)set:(NSData *)key value:(dispatch_data_t)value {
  if (atomic_load_explicit(&detached, memory_order_acquire))
    return;
  os_unfair_lock_lock(&enqueue_lock);
  if (tail_writer != self) {
    WriteBatch *batch = [[NSMutableDictionary alloc] init];
    tail_writer = self;
    tail_batch = batch;
    PendingWrites *pending = nil;
    if (backlog || unwritten.count == 2) {
      if (!backlog)
        backlog = [[NSMutableDictionary alloc] init];
      pending = backlog[_dbPath];
      if (!pending) {
        pending = [[NSMutableDictionary alloc] init];
        backlog[_dbPath] = pending;
        [pending release];
      }
    } else {
      if (!unwritten)
        unwritten = [[NSMutableArray alloc] init];
      NSArray *entry = [[NSArray alloc] initWithObjects:_dbPath, batch, nil];
      [unwritten addObject:entry];
      [entry release];
    }
    dispatch_async(writes(), ^{
      os_unfair_lock_lock(&enqueue_lock);
      if (tail_batch == batch) {
        tail_writer = nil;
        tail_batch = nil;
      }
      os_unfair_lock_unlock(&enqueue_lock);
      @autoreleasepool {
        [self writeBatch:batch];
      }
      // a later batch may already hold a newer value. don't stop readers for the entire sweep.
      if (pending)
        for (NSData *key in batch) {
          os_unfair_lock_lock(&enqueue_lock);
          if (pending[key] == batch)
            [pending removeObjectForKey:key];
          os_unfair_lock_unlock(&enqueue_lock);
        }
      os_unfair_lock_lock(&enqueue_lock);
      if (!pending)
        [unwritten removeObjectAtIndex:0];
      else if (!pending.count) {
        [backlog removeObjectForKey:_dbPath];
        if (!backlog.count) {
          [backlog release];
          backlog = nil;
        }
      }
      os_unfair_lock_unlock(&enqueue_lock);
    });
    [batch release];
  }
  // readers see the transaction at commit, including the last set or removal of each key
  id change = (id)value ?: [NSNull null];
  if (backlog) {
    NSData *name = [key copy];
    tail_batch[name] = change;
    backlog[_dbPath][name] = tail_batch;
    [name release];
  } else {
    tail_batch[key] = change;
  }
  os_unfair_lock_unlock(&enqueue_lock);
}

- (BOOL)lockStore {
  while (flock(_lock_fd, LOCK_EX)) {
    if (errno == EINTR)
      continue;
    NSLog(@"[CacheWriter] Failed to lock DB: %s", strerror(errno));
    return NO;
  }
  return YES;
}

- (int)write:(NSData *)key value:(dispatch_data_t)value {
  sqlite3_stmt *stmt = value ? _stmt : _delete_stmt;
  int rc = sqlite3_bind_blob64(stmt, 1, key.bytes, key.length, SQLITE_STATIC);
  dispatch_data_t flat = NULL;
  if (rc == SQLITE_OK && value) {
    const void *bytes = NULL;
    size_t length = 0;
    flat = dispatch_data_create_map(value, &bytes, &length);
    rc = sqlite3_bind_blob64(stmt, 2, length ? bytes : "", length, SQLITE_STATIC);
  }
  if (rc == SQLITE_OK) {
    rc = sqlite3_step(stmt);
    int reset = sqlite3_reset(stmt);
    if (rc == SQLITE_DONE)
      rc = reset;
  }
  // reset leaves SQLITE_STATIC bindings in place. end both borrows before the block releases the key and data.
  sqlite3_clear_bindings(stmt);
  if (flat)
    dispatch_release(flat);
  return rc;
}

- (void)finishTransaction:(int)rc {
  if (rc == SQLITE_OK)
    rc = sqlite3_exec(_db, "COMMIT", NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    NSLog(@"[CacheWriter] Failed to write (%d): %s", rc, sqlite3_errmsg(_db));
    if (!sqlite3_get_autocommit(_db) && sqlite3_exec(_db, "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK)
      NSLog(@"[CacheWriter] Failed to roll back: %s", sqlite3_errmsg(_db));
  }
  flock(_lock_fd, LOCK_UN);
}

- (void)writeBatch:(NSDictionary *)batch {
  if (![self lockStore])
    return;
  int rc = sqlite3_exec(_db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
  for (NSData *key in batch) {
    if (rc != SQLITE_OK)
      break;
    id value = batch[key];
    rc = [self write:key value:value == [NSNull null] ? NULL : (dispatch_data_t)value];
  }
  [self finishTransaction:rc];
}

- (void)indexArchive:(uint64_t)file keys:(NSData *)keys stride:(uint64_t)stride {
  if (!_archive_stmt) {
    NSString *sql = [NSString stringWithFormat:
        @"INSERT INTO cache_%llu (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = "
         "CASE WHEN length(value) = 0 OR length(value) %% %zu THEN excluded.value ELSE "
         "CAST(substr(value, -%zu) || excluded.value AS BLOB) END",
        _version, sizeof(file), (WMTArchiveFileLimit - 1) * sizeof(file)];
    if (sqlite3_prepare_v2(_db, sql.UTF8String, -1, &_archive_stmt, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to prepare archive index: %s", sqlite3_errmsg(_db));
      return;
    }
  }
  NSMutableData *key = [new_store_key(keys.bytes, stride) autorelease];
  if (![self lockStore])
    return;
  int rc = sqlite3_exec(_db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
  if (rc == SQLITE_OK)
    rc = sqlite3_bind_blob(_archive_stmt, 2, &file, sizeof(file), SQLITE_STATIC);
  for (size_t offset = 0; rc == SQLITE_OK && offset < keys.length; offset += stride) {
    memcpy((uint8_t *)key.mutableBytes + sizeof(stride), (const uint8_t *)keys.bytes + offset, stride);
    rc = sqlite3_bind_blob64(_archive_stmt, 1, key.bytes, key.length, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) {
      rc = sqlite3_step(_archive_stmt);
      int reset = sqlite3_reset(_archive_stmt);
      if (rc == SQLITE_DONE)
        rc = reset;
    }
  }
  sqlite3_clear_bindings(_archive_stmt);
  [self finishTransaction:rc];
}

- (void)dealloc {
  if (_stmt)
    sqlite3_finalize(_stmt);
  sqlite3_finalize(_archive_stmt);
  if (_delete_stmt)
    sqlite3_finalize(_delete_stmt);
  if (_db)
    sqlite3_close(_db);
  if (_lock_fd >= 0)
    close(_lock_fd);
  if (_directory_fd >= 0)
    close(_directory_fd);
  [_dbPath release];
  [super dealloc];
}

@end

int
_CacheReader_alloc_init(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  params->ret_cache = (obj_handle_t)[[CacheReader alloc] initWithPath:path version:params->version];
  [path release];
  return 0;
}

int
_CacheReader_get(void *obj) {
  struct unixcall_cache_get *params = obj;
  NSData *key = new_store_key(params->key.ptr, params->key_length);
  CacheReader *reader = (CacheReader *)params->cache;
  params->ret_data = (obj_handle_t)[reader get:key];
  [key release];
  return 0;
}

int
_CacheWriter_alloc_init(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  params->ret_cache = (obj_handle_t)[[CacheWriter alloc] initWithPath:path version:params->version];
  [path release];
  return 0;
}

int
_CacheWriter_set(void *obj) {
  struct unixcall_cache_set *params = obj;
  NSData *key = new_store_key(params->key.ptr, params->key_length);
  CacheWriter *writer = (CacheWriter *)params->cache;
  [writer set:key value:(dispatch_data_t)params->value_data];
  [key release];
  return 0;
}

void
cache_index_archive(const struct unixcall_generic_index_archive *params) {
  uint64_t stride = params->stride, file = params->file;
  if (!params->writer || !params->keys.ptr || !stride || !params->count || params->count > SIZE_MAX / stride ||
      atomic_load(&detached))
    return;
  CacheWriter *writer = (CacheWriter *)params->writer;
  NSData *keys = [[NSData alloc] initWithBytes:params->keys.ptr length:params->count * stride];
  // an archive can update a key from the preceding batch. keep later writes after it.
  os_unfair_lock_lock(&enqueue_lock);
  tail_writer = nil;
  tail_batch = nil;
  dispatch_async(writes(), ^{
    @autoreleasepool {
      [writer indexArchive:file keys:keys stride:stride];
    }
  });
  os_unfair_lock_unlock(&enqueue_lock);
  [keys release];
}

int
_WMTRemoveOtherVersions(void *obj) {
  struct unixcall_remove_other_versions *params = obj;
  // the calling thread may have no pool of its own
  @autoreleasepool {
    NSString *stem = resolve_cache_dir([NSString stringWithUTF8String:params->stem.ptr], true);
    NSMutableData *archives = [NSMutableData data];
    if (stem)
      remove_other_versions(stem, [NSString stringWithUTF8String:params->kept.ptr], archives);
    params->ret_archives =
        (obj_handle_t)dispatch_data_create(archives.bytes, archives.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  }
  return 0;
}

#ifndef MULLION_NO_PRIVATE_API

extern void MTLSetShaderCachePath(NSString* path);
extern NSString* MTLGetShaderCachePath();

// Metal keeps a working folder ("gpuarchiver-" and six digits) in its cache folder for every binary archive that is
// added to, and leaves it there when the archive and its process are gone (macOS 27.3, 1.6 MB each). every process
// holds the cache folder's lock shared for as long as it lives, so one that takes it alone finds only folders of
// processes that ended: those are removed, off this thread. the lock is this process's alone: one it starts (Wine's
// explorer) does not keep it
static void
remove_archive_folders(NSString *cache) {
  int lock = open([cache stringByAppendingPathComponent:@"mullion.lock"].fileSystemRepresentation,
                  O_RDWR | O_CREAT | O_CLOEXEC, 0666);
  if (lock < 0)
    return;
  NSMutableArray<NSString *> *ended = [NSMutableArray array];
  if (!flock(lock, LOCK_EX | LOCK_NB)) {
    for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:cache error:nil])
      if ([name hasPrefix:@"gpuarchiver-"])
        [ended addObject:[cache stringByAppendingPathComponent:name]];
    // Metal's archiveUsage.db has a 1 MB LMDB map and is never trimmed; once full, every write fails with MDB_MAP_FULL.
    // Remove it synchronously while we hold LOCK_EX before Metal opens it, once past 768 KB.
    NSString *usage = [cache stringByAppendingPathComponent:@"archiveUsage.db"];
    struct stat st;
    if (!stat([usage stringByAppendingPathComponent:@"data.mdb"].fileSystemRepresentation, &st) &&
        st.st_size >= (768 << 10))
      [[NSFileManager defaultManager] removeItemAtPath:usage error:nil];
  }
  while (flock(lock, LOCK_SH) && errno == EINTR)
    ;
  if (ended.count)
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      for (NSString *folder in ended)
        [[NSFileManager defaultManager] removeItemAtPath:folder error:nil];
    });
}

// the bytes a folder takes on disk
static uint64_t
folder_bytes(NSString *folder) {
  uint64_t total = 0;
  NSDirectoryEnumerator *walk = [[NSFileManager defaultManager]
                 enumeratorAtURL:[NSURL fileURLWithPath:folder]
      includingPropertiesForKeys:@[ NSURLTotalFileAllocatedSizeKey ]
                         options:0
                    errorHandler:nil];
  for (NSURL *file in walk) {
    NSNumber *size = nil;
    [file getResourceValue:&size forKey:NSURLTotalFileAllocatedSizeKey error:nil];
    total += size.unsignedLongLongValue;
  }
  return total;
}

// each program keeps its Metal cache in a folder of its own ("mullion/<exe>/com.apple.metal"), which grows by every
// pipeline it compiles, and nothing removed a program's once it was no longer played (2.9 GB for one game here). the
// folders of all programs are held to MULLION_METAL_CACHE_LIMIT MB (default 8192; 0: no limit), checked at most once a
// day: past it, the folders of the programs launched longest ago are emptied, off this thread, but never one a running process holds
// (its lock), nor this process's own. a launch is recorded as its lock file's time
static void
limit_cache_folders(NSString *cache) {
  const char *given = getenv("MULLION_METAL_CACHE_LIMIT");
  uint64_t limit = (given && *given ? strtoull(given, NULL, 10) : 8192) << 20;
  NSString *lock_path = [cache stringByAppendingPathComponent:@"mullion.lock"];
  utimes(lock_path.fileSystemRepresentation, NULL);
  if (!limit)
    return;
  NSString *programs = [[cache stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
  NSString *metal = cache.lastPathComponent;
  if (![programs.lastPathComponent isEqualToString:@"mullion"])
    return; // not the folders dxgi names
  // sizing every program's folder walks thousands of files, CPU time a game or a test pays at its start: once a day
  NSString *stamp = [programs stringByAppendingPathComponent:@".limited"];
  struct stat st;
  if (!stat(stamp.fileSystemRepresentation, &st) && time(NULL) - st.st_mtimespec.tv_sec < 24 * 3600)
    return;
  close(open(stamp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_CLOEXEC, 0666));
  utimes(stamp.fileSystemRepresentation, NULL);
  [cache retain];
  [programs retain];
  [metal retain];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
    @autoreleasepool {
      NSMutableArray<NSArray *> *folders = [NSMutableArray array]; // [path, last launch, bytes]
      uint64_t total = 0;
      for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:programs error:nil]) {
        NSString *folder = [[programs stringByAppendingPathComponent:name] stringByAppendingPathComponent:metal];
        BOOL directory = NO;
        if (![[NSFileManager defaultManager] fileExistsAtPath:folder isDirectory:&directory] || !directory)
          continue;
        uint64_t bytes = folder_bytes(folder);
        total += bytes;
        if ([folder isEqualToString:cache])
          continue;
        struct stat st;
        NSString *lock = [folder stringByAppendingPathComponent:@"mullion.lock"];
        double launched = !stat(lock.fileSystemRepresentation, &st) ? st.st_mtimespec.tv_sec
                          : !stat(folder.fileSystemRepresentation, &st) ? st.st_mtimespec.tv_sec : 0;
        [folders addObject:@[ folder, @(launched), @(bytes) ]];
      }
      [folders sortUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) {
        return [a[1] compare:b[1]];
      }];
      for (NSArray *entry in folders) {
        if (total <= limit)
          break;
        NSString *folder = entry[0];
        int lock = open([folder stringByAppendingPathComponent:@"mullion.lock"].fileSystemRepresentation,
                        O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (lock < 0)
          continue;
        // a program that starts meanwhile waits for its folder to be emptied (remove_archive_folders), and keeps it
        if (!flock(lock, LOCK_EX | LOCK_NB)) {
          for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:folder error:nil])
            if (![name isEqualToString:@"mullion.lock"])
              [[NSFileManager defaultManager] removeItemAtPath:[folder stringByAppendingPathComponent:name] error:nil];
          NSLog(@"[mullion] the Metal caches past %llu MB: emptied %@ (%llu MB)", limit >> 20, folder,
                [entry[2] unsignedLongLongValue] >> 20);
          total -= [entry[2] unsignedLongLongValue];
        }
        close(lock);
      }
    }
    [cache release];
    [programs release];
    [metal release];
  });
}

int
_WMTSetMetalShaderCachePath(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  NSString *resolved_path = resolve_cache_dir(path, false);
  MTLSetShaderCachePath(resolved_path);
  params->ret_success = [MTLGetShaderCachePath() isEqualToString:resolved_path];
  if (params->ret_success) {
    remove_archive_folders(resolved_path);
    limit_cache_folders(resolved_path);
  }
  [path release];
  return 0;
};

#else

int
WMTSetMetalShaderCachePath(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  params->ret_success = 0;
  return 0;
}

#endif
