#pragma once

#include "collections/transparent_map.hpp"
#include "name-resolution/builtin_doc.hpp"

namespace a {

inline void addUnsafeDocs(StringMap<BuiltinDoc>& docs) {
  docs.insert({
      // unsafe
      {"unsafe_get", {"unsafe_get", "unsafe_get(array, index) -> T",
                       "Unchecked element access; no bounds check. On a string, "
                       "returns the raw stored byte (0-255) as an int."}},
      {"unsafe_set", {"unsafe_set", "unsafe_set(array, index, value)",
                       "Unchecked element assignment; no bounds check."}},
      {"unsafe_address_of", {"unsafe_address_of", "unsafe_address_of(value) -> i64",
                             "Pins `value` in the runtime's pointer table so the collector "
                             "keeps it alive, and returns a 1-based handle that "
                             "unsafe_load/unsafe_store/unsafe_offset accept."}},
      {"unsafe_load", {"unsafe_load", "unsafe_load(pointer) -> T",
                       "Reads the value a pointer refers to."}},
      {"unsafe_store", {"unsafe_store", "unsafe_store(pointer, value)",
                        "Writes through a raw pointer."}},
      {"unsafe_offset", {"unsafe_offset", "unsafe_offset(pointer, count) -> *T",
                         "Moves a pointer by a number of elements."}},
  });
}

}  // namespace a
