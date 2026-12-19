#pragma once

#include "collections/transparent_map.hpp"
#include "name-resolution/builtin_doc.hpp"

namespace a {

inline void addIoDocs(StringMap<BuiltinDoc>& docs) {
  docs.insert({
      // io
      {"print", {"print",
                 "print(*objects, sep: String = \" \", end: String = \"\\n\", file: IO = stdout, flush: bool = false) -> void",
                 "Writes values to a stream, separated, with an ending.",
                 ">>> print('Hello, A!')\nHello, A!\n>>> print(1, 2, sep='-')\n1-2",
                 "eprint, open, close, flush"}},
      {"eprint", {"eprint",
                  "eprint(*objects, sep: String = \" \", end: String = \"\\n\", file: IO = stderr, flush: bool = false) -> void",
                  "Writes values to standard error (or file), separated, with an ending.",
                  ">>> eprint('Error: bad input')",
                  "print"}},
      {"open", {"open", "open(path: String, mode: String = \"w\") -> IO",
                "Opens a file for writing; mode is \"w\" (create/truncate), \"a\" (append), or \"r\".",
                ">>> f = open('out.txt', 'w')\n>>> print('A!', file=f)\n>>> close(f)",
                "close, print"}},
      {"close", {"close", "close(stream: IO)",
                 "Closes a handle returned by open().",
                 ">>> close(f)",
                 "open"}},
      {"stdout", {"stdout", "stdout: IO", "The standard output stream handle."}},
      {"stderr", {"stderr", "stderr: IO", "The standard error stream handle."}},
      {"input", {"input", "input([prompt]) -> String", "Reads one line from standard input.",
                 ">>> name = input('Name? ')\n>>> name\nAda"}},
      {"flush", {"flush", "flush()", "Flushes buffered standard output.",
                 ">>> flush()"}},

      // fs (mirrors Python's pathlib / os)
      {"read_file", {"read_file", "read_file(path) -> String", "Reads an entire text file.",
                     ">>> text = read_file('notes.txt')\n>>> text\nHello, A!",
                     "write_file, file_exists"}},
      {"write_file", {"write_file", "write_file(path, content: String | Bytes)", "Creates or replaces a file with text or bytes.",
                      ">>> write_file('out.txt', 'Hello, A!')",
                      "read_file, append_file"}},
      {"append_file", {"append_file", "append_file(path, content: String | Bytes)", "Appends text or bytes to a file.",
                       ">>> append_file('log.txt', 'line 1\\n')",
                       "write_file"}},
      {"file_exists", {"file_exists", "file_exists(path) -> bool", "Whether a path exists.",
                       ">>> file_exists('main.astra')\ntrue",
                       "read_file"}},
      {"file_size", {"file_size", "file_size(path) -> int", "Size of a file in bytes, or -1.",
                     ">>> file_size('main.astra')\n1234",
                     "read_file, file_exists"}},
      {"list_dir", {"list_dir", "list_dir(path) -> [String]", "Sorted entry names of a directory.",
                    ">>> list_dir('.')\n['README.md', 'build', 'main.astra']",
                    "file_exists"}},
      {"remove_file", {"remove_file", "remove_file(path)", "Deletes a file.",
                       ">>> remove_file('tmp.txt')",
                       "file_exists"}},
      {"create_dir", {"create_dir", "create_dir(path)", "Creates a directory and any missing parents.",
                      ">>> create_dir('build')",
                      "remove_dir"}},
      {"remove_dir", {"remove_dir", "remove_dir(path)", "Removes an empty directory.",
                      ">>> remove_dir('build')",
                      "create_dir"}},
      {"rename", {"rename", "rename(old, new)", "Renames or moves a path.",
                  ">>> rename('old.astra', 'new.astra')",
                  "remove_file"}},
      {"current_dir", {"current_dir", "current_dir() -> String", "The process working directory.",
                       ">>> current_dir()\n'/home/user/project'",
                       "list_dir"}},
      {"args", {"args", "args() -> [String]", "The program's arguments, without the program path. `a run prog.astra a b` forwards the words after the file, so a compiled binary and `a run` see the same list.",
                ">>> args()\n['--verbose', 'data.txt']",
                "current_dir, getenv"}},
      {"read_bytes", {"read_bytes", "read_bytes(path) -> [i64]", "Reads an entire file as byte values 0-255.",
                      ">>> fs.read_bytes('model.bin')\n[0, 1, 255]",
                      "write_bytes, read_file"}},
      {"write_bytes", {"write_bytes", "write_bytes(path, bytes: [i64])", "Writes byte values 0-255 to a file.",
                       ">>> fs.write_bytes('out.bin', [0, 255])",
                       "read_bytes, write_file"}},

  });
}

}  // namespace a
