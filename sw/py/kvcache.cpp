#include "kv_cache.hpp"
#include <pybind11/pybind11.h>

namespace py = pybind11;

static std::span<std::byte> asBytes(const py::buffer &b, bool writable) {
  py::buffer_info info = b.request(writable);
  if (info.ndim != 1 || info.itemsize != 1 || info.strides[0] != 1)
    throw std::invalid_argument("expected a contiguous 1-D byte buffer");
  return {static_cast<std::byte *>(info.ptr), static_cast<size_t>(info.size)};
}

PYBIND11_MODULE(kvcache, m) {
  py::class_<KvCache>(m, "KvCache")
      .def(py::init<int32_t, size_t, uint32_t>(), py::arg("vfid"),
           py::arg("cache_bytes"), py::arg("block_bytes"))
      .def("put",
           [](KvCache &c, uint64_t key, const py::buffer &b) {
             auto s = asBytes(b, false);
             py::gil_scoped_release nogil;
             c.put(key, s);
           })
      .def("get",
           [](KvCache &c, uint64_t key, const py::buffer &b) {
             auto s = asBytes(b, true);
             py::gil_scoped_release nogil;
             return c.get(key, s);
           })
      .def("exists", &KvCache::exists, py::call_guard<py::gil_scoped_release>())
      .def("remove", &KvCache::remove,
           py::call_guard<py::gil_scoped_release>());
}
