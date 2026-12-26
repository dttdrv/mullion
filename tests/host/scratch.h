#pragma once
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

// Keep even the verifier's bitcode and the store's children in the runner's temporary directory.
static inline int
scratch_path(char *path, const char *name) {
  const char *dir = getenv("TMPDIR");
  int n = snprintf(path, PATH_MAX, "%s/%s.XXXXXX", dir && *dir ? dir : P_tmpdir, name);
  return n > 0 && n < PATH_MAX;
}

#ifdef __cplusplus
#include <string>

// popen passes the command through /bin/sh. A volume or SDK name can contain a single quote.
inline std::string
shell_path(const std::string &path) {
  std::string quoted = "'";
  for (char c : path) {
    if (c == '\'')
      quoted += "'\\''";
    else
      quoted += c;
  }
  return quoted + "'";
}
#endif
