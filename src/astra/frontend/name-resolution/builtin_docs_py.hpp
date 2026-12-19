#pragma once

#include "collections/transparent_map.hpp"
#include "name-resolution/builtin_doc.hpp"

namespace a {

inline void addPyDocs(StringMap<BuiltinDoc>& docs) {
  docs.insert({
      // py (Python interop)
      {"py_buffer", {"py_buffer", "py_buffer(obj) -> pybuffer",
                     "Zero-copy view over a Python object's buffer protocol "
                     "(numpy arrays, array.array, memoryview, bytearray). "
                     "Supports C-contiguous numeric buffers; index, len(), "
                     "iteration, and item assignment (when writable) work "
                     "directly on the exported memory."}},
      {"py_buffer_info", {"py_buffer_info", "py.buffer_info(buf) -> {String: any}",
                           "Describes a py.buffer as a dict with kind (\"u8\"..\"f64\"), "
                           "itemsize, count and readonly. Panics when the argument is not a "
                           "buffer (call py.buffer first)."}},
      {"py_import_module", {"py_import_module", "py.import_module(name: String) -> pyobject",
                             "Imports and returns a Python module; panics when Python interop "
                             "is unavailable or the import raises. py.module is the same "
                             "function; use py.try_import when the module may be missing."}},
      {"py_try_import_module", {"py_try_import_module", "py.try_import(name: String) -> Result",
                                 "Like py.import_module but returns Result: an unavailable "
                                 "interpreter or a failed import comes back as an Err instead "
                                 "of panicking."}},
      {"py_getattr", {"py_getattr", "py.getattr(obj, name: String, default: any = None) -> any",
                       "Reads an attribute. With the two-argument form a missing attribute "
                       "panics; passing `default` returns it instead."}},
      {"py_try_getattr", {"py_try_getattr", "py.try_getattr(obj, name: String) -> Result",
                           "py.getattr as a Result: a missing attribute or a non-Python "
                           "target comes back as Err."}},
      {"py_setattr", {"py_setattr", "py.setattr(obj, name: String, value: any) -> void",
                       "Sets an attribute; panics when Python refuses it (a read-only or "
                       "slotted object)."}},
      {"py_hasattr", {"py_hasattr", "py.hasattr(obj, name: String) -> bool",
                       "Whether the attribute exists; an error raised by __getattr__ is "
                       "cleared and reported as false rather than propagating."}},
      {"py_delattr", {"py_delattr", "py.delattr(obj, name: String) -> void",
                       "Deletes an attribute; panics when it is missing or the object does "
                       "not allow deletion."}},
      {"py_getitem", {"py_getitem", "py.getitem(obj, key: any) -> any",
                       "obj[key] with the key converted to a Python value; panics when the "
                       "lookup raises (IndexError, KeyError, ...)."}},
      {"py_setitem", {"py_setitem", "py.setitem(obj, key: any, value: any) -> void",
                       "obj[key] = value; panics when the assignment raises."}},
      {"py_delitem", {"py_delitem", "py.delitem(obj, key: any) -> void",
                       "del obj[key]; panics when the deletion raises."}},
      {"py_call_obj", {"py_call_obj", "py.call(fn, args: [any], kwargs: {String: any} | None = None) -> any",
                        "Calls a Python callable with positional `args` and optional keyword "
                        "`kwargs`; panics when the call raises, after converting the Python "
                        "exception to an A error. py.try_call returns it as a Result instead."}},
      {"py_try_call_obj", {"py_try_call_obj", "py.try_call(fn, args: [any], kwargs: {String: any} | None = None) -> Result",
                            "py.call as a Result: an exception raised inside Python becomes "
                            "Err instead of a panic."}},
      {"py_call_method", {"py_call_method", "py.call_method(obj, name: String, args: [any], kwargs: {String: any} | None = None) -> any",
                           "Calls `obj.name(*args, **kwargs)`; panics when the method is "
                           "missing or raises. py.try_call_method returns a Result instead."}},
      {"py_try_call_method", {"py_try_call_method", "py.try_call_method(obj, name: String, args: [any], kwargs: {String: any} | None = None) -> Result",
                               "py.call_method as a Result."}},
      {"py_is_pyobject", {"py_is_pyobject", "py.is_pyobject(value: any) -> bool",
                           "True when the value is a wrapped Python object. py.is_object is "
                           "the same function."}},
      {"py_repr", {"py_repr", "py.repr(obj) -> String",
                    "Python's repr() of the object, as an A String."}},
      {"py_contains", {"py_contains", "py.contains(obj, value: any) -> bool",
                        "`value in obj` for a Python container; panics when the container "
                        "does not support membership testing."}},
      {"py_truthy", {"py_truthy", "py.truthy(obj) -> bool",
                      "Python's bool() of the object, so a numpy array follows its "
                      "ambiguous-truth rules rather than A's."}},
      {"py_type", {"py_type", "py.type_name(obj) -> String",
                    "The Python type's __name__ (\"ndarray\", \"dict\", ...); panics when the "
                    "argument is not a Python object."}},
  });
}

}  // namespace a
