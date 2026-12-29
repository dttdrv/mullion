// contract: the bridge's shader store (src/winemetal/unix/cache.c), which converted shaders are kept in between
// runs. a lookup returns the bytes last stored under its key, or nothing, from any number of threads at once; writes
// are queued and take effect in the order they were asked for, a removal among them; and a process that ends in
// order has stored everything it queued, so the next process finds it. Wine's process detach must finish the writes
// before the Unix exit handlers run, and MULLION_CACHE_ROOT moves relative cache paths under one directory. what one
// version of the converter stored is a file of its own. an archive appends its file to each pipeline's list, keeping
// only the newest files. a process that opens the store at one version removes idle older versions, with those
// of a store from before versions had their own, and keeps newer versions' and everything else. the pipeline archive's
// files (d3d12_device.cpp, WMTRemoveOtherVersions) go the same way: those of older converter versions, and those named
// before versions, go, and this version's, newer versions', another Metal version's and the store's stay.
// the keys and sizes differ per entry and every byte of a value follows from its key, so a lookup that returns
// another entry's bytes, or part of its own, is told from a right one.
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <spawn.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define WINEMETAL_API
#include "winemetal.h"

obj_handle_t unix_CacheReader_alloc_init(const char *path, uint64_t version);
obj_handle_t unix_CacheReader_get(obj_handle_t reader, const void *key, uint64_t length);
obj_handle_t unix_CacheWriter_alloc_init(const char *path, uint64_t version);
void unix_CacheWriter_set(obj_handle_t writer, const void *key, uint64_t key_length, obj_handle_t value);
int _CacheWriter_finish(void *obj);
obj_handle_t unix_WMTRemoveOtherVersions(const char *stem, const char *kept);
void unix_CacheWriter_indexArchive(obj_handle_t writer, const void *keys, uint64_t stride, uint64_t count, uint64_t file);
NSString *resolve_cache_dir(NSString *path, bool path_is_file);
extern char **environ;

enum { kThreads = 12, kEach = 200, kQueued = 1000 };
struct archive_index {
  obj_handle_t writer;
  const uint64_t *keys;
  uint64_t stride, count, file;
};

static void
index_archive(const struct archive_index *index) {
  unix_CacheWriter_indexArchive(index->writer, index->keys, index->stride, index->count, index->file);
}

static obj_handle_t reader, writer;
static atomic_int wrong;

static void
put(uint64_t key, dispatch_data_t value) {
  unix_CacheWriter_set(writer, &key, sizeof(key), (obj_handle_t)value);
}

static dispatch_data_t
get(uint64_t key) {
  return (dispatch_data_t)unix_CacheReader_get(reader, &key, sizeof(key));
}

static bool
has_files(uint64_t key, const uint64_t *files, size_t count) {
  dispatch_data_t value = get(key);
  if (!value)
    return false;
  const void *bytes;
  size_t size;
  dispatch_data_t flat = dispatch_data_create_map(value, &bytes, &size);
  bool right = size == count * sizeof(*files) && !memcmp(bytes, files, size);
  dispatch_release(flat);
  dispatch_release(value);
  return right;
}

static int
compare_time(const void *a, const void *b) {
  uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
  return (left > right) - (left < right);
}

// tiny records isolate queue lookup. each group ends with an archive, as when a shard fills.
static int
benchmark_store(int lock) {
  enum { groups = 512, per_group = 32, count = groups * per_group };
  uint64_t elapsed[groups], keys[per_group];
  unsigned unexpected = 0, missing = 0;
  struct archive_index index = {writer, keys, sizeof(*keys), per_group, 0};
  uint64_t started = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  for (uint64_t group = 0; group < groups; group++) {
    uint64_t begin = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned i = 0; i < per_group; i++) {
      uint64_t key = group * per_group + i;
      keys[i] = count + key;
      dispatch_data_t found = get(keys[i]);
      if (found) {
        dispatch_release(found);
        unexpected++;
      }
      dispatch_data_t value = dispatch_data_create(&key, sizeof(key), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
      put(key, value);
      dispatch_release(value);
    }
    index.file = group + 1;
    index_archive(&index);
    elapsed[group] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - begin;
  }
  uint64_t submitted = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  for (uint64_t key = 0; key < count; key++)
    missing += !has_files(key, &key, 1);
  uint64_t read = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  if (lock >= 0)
    close(lock);
  if (_CacheWriter_finish(NULL))
    return printf("failed: did not drain %d records\n", count), 1;
  uint64_t stored = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  if (unexpected || missing)
    return printf("failed: %u unexpected archives, %u missing shader values\n", unexpected, missing), 1;
  for (uint64_t key = 0; key < count; key++) {
    uint64_t file = key / per_group + 1;
    if (!has_files(key, &key, 1) || !has_files(count + key, &file, 1))
      return printf("failed: stored value or archive file for %llu\n", key), 1;
  }
  qsort(elapsed, groups, sizeof(*elapsed), compare_time);
  printf("shader store %s, %d records, %d archive updates, submit %.3f ms, lookup %.3f ms, drain %.3f ms, "
         "submit through drain %.3f ms, submit per %d records p50 %.3f us, p95 %.3f us, p99 %.3f us, max %.3f us\n",
         lock >= 0 ? "held" : "free", count, groups, (submitted - started) / 1e6, (read - submitted) / 1e6,
         (stored - read) / 1e6, (stored - started) / 1e6, per_group, elapsed[groups / 2] / 1e3,
         elapsed[groups * 95 / 100] / 1e3, elapsed[groups * 99 / 100] / 1e3, elapsed[groups - 1] / 1e3);
  return 0;
}

// from a few bytes to several of the store's pages
static size_t
size_of(uint64_t key) {
  return 16 + (key * 2654435761u) % 20000;
}

static uint8_t
byte_of(uint64_t key, size_t at, uint8_t version) {
  return (uint8_t)(key * 31 + at * 7 + version);
}

static void
store(uint64_t key, uint8_t version) {
  size_t size = size_of(key);
  uint8_t *bytes = malloc(size);
  for (size_t i = 0; i < size; i++)
    bytes[i] = byte_of(key, i, version);
  dispatch_data_t value = dispatch_data_create(bytes, size, NULL, DISPATCH_DATA_DESTRUCTOR_FREE);
  put(key, value);
  dispatch_release(value);
}

static bool
holds(uint64_t key, uint8_t version) {
  dispatch_data_t value = get(key);
  if (!value)
    return false;
  const void *bytes;
  size_t size;
  dispatch_data_t flat = dispatch_data_create_map(value, &bytes, &size);
  bool right = size == size_of(key);
  for (size_t i = 0; right && i < size; i++)
    right = ((const uint8_t *)bytes)[i] == byte_of(key, i, version);
  dispatch_release(flat);
  dispatch_release(value);
  return right;
}

// writes are queued: the last one asked for is stored last
static bool
stored_after(uint64_t key, uint8_t version) {
  for (int i = 0; i < 60000; i++) {
    if (holds(key, version))
      return true;
    usleep(500);
  }
  return false;
}

static void *
storing_thread(void *thread) {
  uint64_t base = (uint64_t)thread << 32;
  for (uint64_t i = 0; i < kEach; i++) {
    store(base | i, 0);
    // beside lookups of what may not be stored yet
    dispatch_data_t value = get(base | (i / 2));
    if (value)
      dispatch_release(value);
  }
  return NULL;
}

static void *
looking_thread(void *thread) {
  uint64_t base = (uint64_t)thread << 32;
  for (uint64_t i = 0; i < kEach; i++)
    if (!holds(base | i, 0)) {
      printf("wrong: entry %llu of thread %llu is not what was stored\n", i, base >> 32);
      atomic_fetch_add(&wrong, 1);
    }
  return NULL;
}

int
main(int argc, char **argv) {
  char made[] = "/tmp/mullion_shader_store.XXXXXX";
  const char *directory = argc > 2 ? argv[2] : mkdtemp(made);
  if (!directory)
    return printf("failed: no temporary directory\n"), 1;
  if (argc == 1) {
    // Relative paths serve the framework cache, shader store and binary archives. A test or application
    // that names its own absolute cache must still get exactly that directory.
    if (setenv("MULLION_CACHE_ROOT", directory, 1))
      return printf("failed: could not set the cache root\n"), 1;
    NSString *root = [NSString stringWithUTF8String:directory];
    NSString *expected = [root stringByAppendingPathComponent:@"mullion"];
    if (![resolve_cache_dir(@"mullion", false) isEqualToString:expected] ||
        ![resolve_cache_dir(root, false) isEqualToString:root] ||
        ![[NSFileManager defaultManager] fileExistsAtPath:expected]) {
      [[NSFileManager defaultManager] removeItemAtPath:root error:nil];
      return printf("failed: Mullion ignored the custom cache root\n"), 1;
    }
  }
  NSString *path = [NSString stringWithFormat:@"%s/shaders_test.db", directory];
  bool other = argc > 1 && !strcmp(argv[1], "other");
  uint64_t version = other ? 2 : 1;
  if (argc == 1) {
    // The existing table lets a writer open in rollback mode if it ignores the failed switch to WAL.
    NSString *database = [NSString stringWithFormat:@"%s/shaders_test.v1.db", directory];
    sqlite3 *locked = NULL;
    if (sqlite3_open(database.fileSystemRepresentation, &locked) != SQLITE_OK ||
        sqlite3_exec(locked, "PRAGMA journal_mode=DELETE; CREATE TABLE cache_1(key BLOB PRIMARY KEY, value BLOB NOT NULL);"
                             "CREATE TRIGGER reject_zero BEFORE INSERT ON cache_1 WHEN new.value = zeroblob(8) "
                             "BEGIN SELECT RAISE(ABORT, 'rejected test write'); END;"
                             "BEGIN; SELECT * FROM cache_1;", NULL, NULL, NULL) != SQLITE_OK)
      return printf("failed: setting up a reader in rollback mode: %s\n", sqlite3_errmsg(locked)), 1;
    obj_handle_t rejected = unix_CacheWriter_alloc_init(path.UTF8String, version);
    sqlite3_close(locked);
    if (rejected)
      return printf("wrong: a writer opened while another reader prevented WAL mode\n"), 1;
  }
  writer = unix_CacheWriter_alloc_init(path.UTF8String, version);
  reader = unix_CacheReader_alloc_init(path.UTF8String, version);
  if (!writer || !reader)
    return printf("failed: the store did not open\n"), 1;
  // the process of another version, which stores one entry and ends
  if (other) {
    store(1, 0);
    return 0;
  }
  const uint64_t queued = (uint64_t)1 << 40, detached = (uint64_t)1 << 41;
  const uint64_t keys[] = {9010, 9011, 9012, 9013, 9014, 9015};
  struct archive_index index = {writer, keys, sizeof(*keys), 1, 9};
  // the process that only queues, and ends
  if (argc > 1 && !strcmp(argv[1], "queue")) {
    for (uint64_t i = 0; i < kQueued; i++)
      store(queued | i, 3);
    // a valid list, an empty BLOB and a partial file number from an older store
    index_archive(&index);
    put(keys[1], dispatch_data_empty);
    dispatch_data_t partial = dispatch_data_create("x", 1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    put(keys[2], partial);
    dispatch_release(partial);
    return 0;
  }
  bool detach = argc > 1 && !strcmp(argv[1], "detach");
  bool blocked = argc > 1 && !strcmp(argv[1], "blocked");
  bool pressure = argc == 2 && !strcmp(argv[1], "bench-held");
  int fd = -1;
  if (detach || blocked || pressure) {
    NSString *lock = [NSString stringWithFormat:@"%s/shaders_test.v1.db-lock", directory];
    fd = open(lock.fileSystemRepresentation, O_RDWR);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB))
      return printf("failed: could not block the store writer\n"), 1;
  }
  if (pressure || (argc == 2 && !strcmp(argv[1], "bench"))) {
    int result = benchmark_store(fd);
    [(id)reader release];
    [(id)writer release];
    [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:directory] error:nil];
    if (!result)
      puts("passed");
    return result;
  }
  if (detach) {
    for (uint64_t i = 0; i < kEach; i++)
      store(detached | i, 4);
    index.count = sizeof(keys) / sizeof(*keys);
    index.file = 11;
    index_archive(&index);
    // neither rejected write may roll back the shaders or archive entries on either side.
    index.count = 1;
    index.file = 0;
    index_archive(&index);
    dispatch_data_t rejected =
        dispatch_data_create(&index.file, sizeof(index.file), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    put(detached, rejected);
    dispatch_release(rejected);
    index.file = 12;
    index_archive(&index);
    uint64_t file = 13;
    dispatch_data_t replacement = dispatch_data_create(&file, sizeof(file), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    put(keys[3], replacement);
    dispatch_release(replacement);
    put(keys[4], NULL);
    index.keys = keys + 3;
    index.count = 3;
    index.file = 17;
    index_archive(&index);
    index.keys = keys + 5;
    index.count = 1;
    for (index.file = 20; index.file <= 20 + WMTArchiveFileLimit; index.file++)
      index_archive(&index);
    close(fd);
    [(id)writer release];
    // Wine can end the Unix process before atexit finishes. Only the bridge's detach handler gets to drain here.
    _exit(_CacheWriter_finish(NULL));
  }
  if (blocked) {
    alarm(16);
    // A competing writer can outlive the last PE thread. Keep the lock through normal Unix exit: a second
    // unbounded drain in atexit would never return. The alarm also catches an unbounded first wait.
    // no write can reach disk. lookups must see the latest set or removal even across archive updates.
    store(detached, 5);
    store(detached + 1, 5);
    store(detached + 2, 5);
    index_archive(&index);
    store(detached, 6);
    index_archive(&index);
    put(detached + 1, NULL);
    index_archive(&index);
    store(detached, 7);
    if (!holds(detached, 7) || get(detached + 1) || !holds(detached + 2, 5)) {
      close(fd);
      return printf("wrong: a queued replacement, removal or earlier write was lost before commit\n"), 1;
    }
    [(id)writer release];
    if (!_CacheWriter_finish(NULL))
      return printf("wrong: reported a completed drain while the store is locked\n"), 1;
    _CacheWriter_finish(NULL);
    return 0;
  }

  pthread_t threads[kThreads];
  for (uintptr_t t = 0; t < kThreads; t++)
    pthread_create(&threads[t], NULL, storing_thread, (void *)(t + 1));
  for (int t = 0; t < kThreads; t++)
    pthread_join(threads[t], NULL);
  // set, removed, set again stays; set, removed is gone
  store(9001, 1);
  put(9001, NULL);
  store(9001, 2);
  store(9002, 1);
  put(9002, NULL);
  store(9003, 0);
  if (!stored_after(9003, 0))
    return printf("failed: the queued writes were not stored\n"), 1;
  if (!holds(9001, 2)) {
    printf("wrong: an entry set, removed and set again is not the last one set\n");
    wrong++;
  }
  if (get(9002)) {
    printf("wrong: an entry set and then removed is still stored\n");
    wrong++;
  }
  for (uintptr_t t = 0; t < kThreads; t++)
    pthread_create(&threads[t], NULL, looking_thread, (void *)(t + 1));
  for (int t = 0; t < kThreads; t++)
    pthread_join(threads[t], NULL);

  char *arguments[] = {argv[0], "queue", (char *)directory, NULL};
  pid_t child;
  int status = -1;
  if (posix_spawn(&child, argv[0], NULL, NULL, arguments, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: the queueing process ended with %d\n", status), 1;
  unsigned missing = 0;
  for (uint64_t i = 0; i < kQueued; i++)
    missing += !holds(queued | i, 3);
  if (missing) {
    printf("wrong: %u of %d entries a process queued before it ended are not stored\n", missing, kQueued);
    wrong++;
  }
  arguments[1] = "detach";
  if (posix_spawn(&child, argv[0], NULL, NULL, arguments, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: the detaching process ended with %d\n", status), 1;
  missing = 0;
  for (uint64_t i = 0; i < kEach; i++)
    missing += !holds(detached | i, 4);
  if (missing) {
    printf("wrong: %u of %d entries not stored at process detach\n", missing, kEach);
    wrong++;
  }
  uint64_t latest[WMTArchiveFileLimit];
  for (unsigned i = 0; i < WMTArchiveFileLimit; i++)
    latest[i] = 21 + i;
  if (!has_files(keys[0], (uint64_t[]){9, 11, 12}, 3) || !has_files(keys[1], (uint64_t[]){11}, 1) ||
      !has_files(keys[2], (uint64_t[]){11}, 1) || !has_files(keys[3], (uint64_t[]){13, 17}, 2) ||
      !has_files(keys[4], (uint64_t[]){17}, 1) || !has_files(keys[5], latest, WMTArchiveFileLimit)) {
    printf("wrong: archive files were lost or stored out of order across process detach\n");
    wrong++;
  }
  arguments[1] = "blocked";
  if (posix_spawn(&child, argv[0], NULL, NULL, arguments, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: process detaching with a blocked writer ended with %d\n", status), 1;
  if (!holds(detached, 4)) {
    printf("wrong: a blocked write changed the stored value\n");
    wrong++;
  }
  // a newer converter may start while an older one still uses the database and its WAL.
  char *another[] = {argv[0], "other", (char *)directory, NULL};
  NSFileManager *files = [NSFileManager defaultManager];
  NSString *folder = [NSString stringWithUTF8String:directory];
  if (posix_spawn(&child, argv[0], NULL, NULL, another, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: the concurrent version ended with %d\n", status), 1;
  if (![files fileExistsAtPath:[folder stringByAppendingPathComponent:@"shaders_test.v1.db"]]) {
    printf("wrong: a newer converter removed a live shader store\n");
    wrong++;
  }
  [(id)reader release];
  [(id)writer release];
  if (_CacheWriter_finish(NULL))
    return printf("failed: could not drain the original store\n"), 1;
  // files as an earlier store left them, and two that are not the store's
  NSArray<NSString *> *left = @[@"shaders_test.db", @"shaders_test.db-wal", @"shaders_test.v0.db"];
  NSArray<NSString *> *unrelated = @[@"shaders_tests.db", @"pipelines_400_0.metallib"];
  for (NSString *name in [left arrayByAddingObjectsFromArray:unrelated])
    [files createFileAtPath:[folder stringByAppendingPathComponent:name] contents:[NSData data] attributes:nil];
  if (posix_spawn(&child, argv[0], NULL, NULL, another, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: the process of another version ended with %d\n", status), 1;
  NSArray<NSString *> *now = [files contentsOfDirectoryAtPath:folder error:nil];
  if (![now containsObject:@"shaders_test.v2.db"]) {
    printf("wrong: the other version's store is not a file of its own\n");
    wrong++;
  }
  for (NSString *name in now)
    if ([name hasPrefix:@"shaders_test.v1."] || [left containsObject:name]) {
      printf("wrong: %s is still there after another version opened the store\n", name.UTF8String);
      wrong++;
    }
  for (NSString *name in unrelated)
    if (![now containsObject:name]) {
      printf("wrong: %s, which is not the store's, was removed\n", name.UTF8String);
      wrong++;
    }
  // the archive's files of Metal version 400 at converter version 2, a newer converter version whose number starts as
  // 2 does (kept so an older runtime sharing the cache does not delete a newer one's), and another Metal version's,
  // beside those it removes: an older version's, a shard written halfway, and shards from before versions
  NSArray<NSString *> *archived = @[@"pipelines_400_v2_0.metallib", @"pipelines_400_v2_1.metallib",
                                    @"pipelines_400_v2_2.metallib.new", @"pipelines_400_v21_0.metallib",
                                    @"pipelines_320_v1_0.metallib"],
                      *stale = @[@"pipelines_400_v1_0.metallib", @"pipelines_400_v1_1.metallib.new",
                                 @"pipelines_400_0.metallib", @"pipelines_400_7.metallib"];
  for (NSString *name in [archived arrayByAddingObjectsFromArray:stale]) {
    NSData *contents = [name isEqualToString:archived[1]] ? [NSMutableData dataWithLength:37] : [NSData data];
    [files createFileAtPath:[folder stringByAppendingPathComponent:name] contents:contents attributes:nil];
  }
  NSArray<NSString *> *before = [files contentsOfDirectoryAtPath:folder error:nil];
  obj_handle_t archives = unix_WMTRemoveOtherVersions(
      [folder stringByAppendingPathComponent:@"pipelines_400_"].UTF8String,
      [folder stringByAppendingPathComponent:@"pipelines_400_v2_"].UTF8String
  );
  const void *bytes;
  size_t size;
  dispatch_data_t list = dispatch_data_create_map((dispatch_data_t)archives, &bytes, &size);
  struct WMTArchiveFile found[2];
  bool sized = size == sizeof(found);
  if (sized) {
    memcpy(found, bytes, size);
    for (unsigned i = 0; i < 2; i++)
      sized &= found[i].file != found[1 - i].file && found[i].file <= 1 && found[i].bytes == (found[i].file ? 37 : 0);
  }
  if (!sized) {
    printf("wrong: the archive listed the wrong files or sizes\n");
    wrong++;
  }
  dispatch_release(list);
  dispatch_release((dispatch_data_t)archives);
  now = [files contentsOfDirectoryAtPath:folder error:nil];
  for (NSString *name in before)
    if ([now containsObject:name] == [stale containsObject:name]) {
      printf("wrong: %s was %s\n", name.UTF8String, [stale containsObject:name] ? "kept" : "removed");
      wrong++;
    }
  [files removeItemAtPath:folder error:nil];
  printf(wrong ? "failed: %d wrong\n" : "passed\n", atomic_load(&wrong));
  return wrong != 0;
}
