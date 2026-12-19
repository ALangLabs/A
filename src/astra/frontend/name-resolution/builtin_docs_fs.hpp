#pragma once

#include "collections/transparent_map.hpp"
#include "name-resolution/builtin_doc.hpp"

namespace a {

// The `fs` and `env` members that are thin covers over os.c primitives. Each
// entry is keyed by the resolved builtin symbol, so the same text serves
// `fs.getenv` and `env.getenv`.
inline void addFsDocs(StringMap<BuiltinDoc>& docs) {
  docs.insert({
      // process identity
      {"os_chdir", {"os_chdir", "fs.chdir(path: String) -> void",
                     "Changes the process working directory; panics with the errno text when it cannot."}},
      {"os_getpid", {"os_getpid", "fs.getpid() -> i64", "This process's id."}},
      {"os_getppid", {"os_getppid", "fs.getppid() -> i64", "The parent process's id."}},
      {"os_getuid", {"os_getuid", "fs.getuid() -> i64", "Real user id."}},
      {"os_geteuid", {"os_geteuid", "fs.geteuid() -> i64", "Effective user id."}},
      {"os_getgid", {"os_getgid", "fs.getgid() -> i64", "Real group id."}},
      {"os_getegid", {"os_getegid", "fs.getegid() -> i64", "Effective group id."}},
      {"os_getlogin", {"os_getlogin", "fs.getlogin() -> String",
                        "The login name, falling back to $USER then $LOGNAME "
                        "(USERNAME on Windows); \"\" when none is available."}},
      {"os_cpu_count", {"os_cpu_count", "fs.cpu_count() -> i64", "Number of online CPUs."}},
      {"os_gethostname", {"os_gethostname", "fs.gethostname() -> String",
                           "The machine's host name; panics when the system cannot report it."}},
      {"os_getloadavg", {"os_getloadavg", "fs.getloadavg() -> [f64]",
                          "The 1-, 5- and 15-minute load averages."}},
      {"os_uname", {"os_uname", "fs.uname() -> (String, String, String, String, String)",
                     "(sysname, nodename, release, version, machine); the three middle "
                     "fields are empty on Windows, whose machine is PROCESSOR_ARCHITECTURE. "
                     "Panics when uname(2) fails."}},

      // stat / permissions
      {"os_stat", {"os_stat", "fs.stat(path: String) -> (i64, i64, i64, i64, i64, i64, i64, f64, f64, f64, bool, bool, bool)",
                    "Follows symlinks. A 13-element tuple: mode, ino, dev, nlink, uid, gid, "
                    "size, atime, mtime, ctime, is_file, is_dir, is_symlink. A missing or "
                    "inaccessible path returns an EMPTY tuple, not a panic — check "
                    "len(st) == 0 before indexing."}},
      {"os_lstat", {"os_lstat", "fs.lstat(path: String) -> (i64, i64, i64, i64, i64, i64, i64, f64, f64, f64, bool, bool, bool)",
                     "Like fs.stat but does not follow a symlink, so is_symlink can be true. "
                     "A missing path returns an empty tuple."}},
      {"os_access", {"os_access", "fs.access(path: String, mode: i64 = 0) -> bool",
                      "POSIX access(2): true when `mode` (0 F_OK, 1 X_OK, 2 W_OK, 4 R_OK) is "
                      "permitted. Windows approximates it with existence plus the read-only "
                      "attribute; X_OK behaves like F_OK there."}},
      {"os_chmod", {"os_chmod", "fs.chmod(path: String, mode: i64) -> void",
                     "Panics on failure. Windows maps only the owner-write bit "
                     "(0200) to and from FILE_ATTRIBUTE_READONLY."}},
      {"os_chown", {"os_chown", "fs.chown(path: String, uid: i64, gid: i64) -> void",
                     "Panics on failure; not supported on Windows (it panics there)."}},
      {"os_ismount", {"os_ismount", "fs.ismount(path: String) -> bool",
                       "True when the path is a mount point: its device id differs from its "
                       "parent's, and / always counts. False for a path that does not exist."}},
      {"os_disk_usage", {"os_disk_usage", "fs.disk_usage(path: String) -> (i64, i64, i64)",
                          "(total, used, free) bytes on the filesystem holding `path`, from "
                          "statvfs(2); panics when the path cannot be stat'ed, and is not "
                          "supported on Windows."}},

      // links and directories
      {"os_symlink", {"os_symlink", "fs.symlink(target: String, link: String) -> void",
                       "Creates a symbolic link at `link` pointing at `target`; panics on "
                       "failure, and is not supported on Windows."}},
      {"os_link", {"os_link", "fs.link(src: String, dst: String) -> void",
                    "Creates a hard link `dst` to `src`; panics on failure, and is not "
                    "supported on Windows."}},
      {"os_readlink", {"os_readlink", "fs.readlink(path: String) -> String",
                        "The target of a symbolic link, read with a buffer that doubles "
                        "until it fits; panics when the path is not a link."}},
      {"os_utime", {"os_utime", "fs.utime(path: String, atime: f64 = now, mtime: f64 = now) -> void",
                     "Sets access and modification times in seconds since the epoch; omitting "
                     "them touches to the current time (Python's os.utime). Panics on "
                     "failure; not supported on Windows."}},
      {"os_mkdir", {"os_mkdir", "fs.mkdir(path: String, mode: i64 = 0o777) -> void",
                     "Creates ONE directory (no parents); panics with the errno text when it "
                     "cannot, so create the parents first."}},
      {"os_rmdir", {"os_rmdir", "fs.rmdir(path: String) -> void",
                     "Removes an empty directory; panics when it is missing or not empty."}},
      {"os_truncate", {"os_truncate", "fs.truncate(path: String, length: i64) -> void",
                        "Sets the file length, zero-filling when it grows; panics on failure."}},

      // environment
      {"os_environ", {"os_environ", "fs.environ() -> {String: String}",
                       "Every environment variable as a map (the \"=C:=...\" pseudo entries "
                       "are skipped on Windows)."}},
      {"os_getenv", {"os_getenv", "fs.getenv(key: String) -> String | None",
                      "None when the key is unset, so an empty value stays distinguishable "
                      "from a missing key. env.getenv is the same function."}},
      {"os_setenv", {"os_setenv", "fs.setenv(key: String, value: String, overwrite: bool = true) -> void",
                      "Sets a variable for this process; with overwrite false an existing "
                      "value is left alone. Panics on failure."}},
      {"os_unsetenv", {"os_unsetenv", "fs.unsetenv(key: String) -> void",
                        "Removes the variable if it is set; panics on failure. env.unset is "
                        "the same function."}},

      // processes and misc
      {"os_system", {"os_system", "fs.system(command: String) -> i64",
                      "Runs a shell and returns the exit STATUS, not the raw wait word: a "
                      "command that exits 3 gives 3, a signalled command gives -signal, and "
                      "-1 means the shell never started."}},
      {"os_popen", {"os_popen", "fs.popen(command: String) -> String",
                     "Runs the shell command and returns its stdout; stderr is not captured. "
                     "Panics when the shell cannot be started."}},
      {"os_kill", {"os_kill", "fs.kill(pid: i64, signal: i64) -> void",
                    "POSIX kill(2); panics when the signal cannot be delivered. Windows "
                    "ignores the signal and terminates the process."}},
      {"os_urandom", {"os_urandom", "fs.urandom(n: i64) -> [i64]",
                       "n cryptographically secure bytes as integers 0..255 (the shape of "
                       "random.randbytes). Panics on a negative size or a short read, and is "
                       "not supported on Windows."}},
      {"os_umask", {"os_umask", "fs.umask(mask: i64) -> i64",
                     "Sets the process file-mode creation mask and returns the previous one; "
                     "not supported on Windows."}},
      {"os_getpagesize", {"os_getpagesize", "fs.getpagesize() -> i64",
                           "The system memory page size in bytes (4096 when sysconf reports "
                           "nothing)."}},
      {"os_exit", {"os_exit", "fs.exit(code: i64 = 0) -> void",
                    "Flushes stdout and stderr, then terminates the process immediately "
                    "with `code`."}},
  });
}

}  // namespace a
