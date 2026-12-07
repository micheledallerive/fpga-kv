#include "kv_cache.hpp"
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

using namespace kvcache;

namespace py = pybind11;

static std::span<std::byte> asBytes(const py::buffer &b) {
  py::buffer_info info = b.request(true);
  if (info.ndim != 1 || info.itemsize != 1 || info.strides[0] != 1)
    throw std::invalid_argument(
        "expected a contiguous, writable 1-D byte buffer");
  return {static_cast<std::byte *>(info.ptr), static_cast<size_t>(info.size)};
}

// The KvBuffers of a Python list; needs the GIL, so call before releasing it
static std::vector<const KvBuffer *> asKvBuffers(const py::list &bufs) {
  std::vector<const KvBuffer *> out;
  out.reserve(bufs.size());
  for (const py::handle &b : bufs)
    out.push_back(&b.cast<const KvBuffer &>());
  return out;
}

PYBIND11_MODULE(kvcache, m) {
  // No constructor: made by KvCache.register_buffer. Unmaps when collected;
  // a no-op if its KvCache is already gone.
  py::class_<KvBuffer>(m, "KvBuffer")
      .def_property_readonly("ptr",
                             [](const KvBuffer &b) {
                               return reinterpret_cast<uintptr_t>(
                                   b.asSpan().data());
                             })
      .def_property_readonly(
          "size", [](const KvBuffer &b) { return b.asSpan().size(); });

  py::class_<KvCache>(m, "KvCache")
      .def(py::init(&kvcache::KvCache::owned), py::arg("vfid"),
           py::arg("cache_bytes"), py::arg("block_bytes"),
           py::arg("pin_granularity") = kPinGranularity)
      // Second handle to the cache another process (or object) owns
      .def_static("attach", &kvcache::KvCache::attach, py::arg("vfid"),
                  py::arg("block_bytes") = py::none())
      // Host memory exposing the buffer protocol (numpy, memoryview). The
      // KvBuffer keeps the Python object alive.
      .def(
          "register_buffer",
          [](KvCache &c, const py::buffer &b) {
            auto s = asBytes(b);
            return c.registerBuffer(s.data(), s.size());
          },
          py::arg("buffer"), py::keep_alive<0, 2>())
      // Raw address, e.g. torch.Tensor.data_ptr() of a GPU tensor. The caller
      // keeps the memory alive until the KvBuffer is gone.
      .def(
          "register_buffer",
          [](KvCache &c, uintptr_t ptr, size_t size) {
            return c.registerBuffer(reinterpret_cast<void *>(ptr), size);
          },
          py::arg("ptr"), py::arg("size"))
      .def("put", &KvCache::put, py::arg("key"), py::arg("buffer"),
           py::call_guard<py::gil_scoped_release>())
      .def("get", &KvCache::get, py::arg("key"), py::arg("buffer"),
           py::call_guard<py::gil_scoped_release>())
      .def(
          "put_many",
          [](KvCache &c, const std::vector<uint64_t> &keys,
             const py::list &bufs) {
            if (keys.size() != bufs.size())
              throw std::invalid_argument(
                  "keys and buffers must have the same length");
            auto kv = asKvBuffers(bufs);
            std::vector<KvCache::PutRequest> reqs;
            reqs.reserve(keys.size());
            for (size_t i = 0; i < keys.size(); ++i)
              reqs.push_back({keys[i], kv[i]});
            py::gil_scoped_release nogil;
            return c.put_many(reqs);
          },
          py::arg("keys"), py::arg("buffers"))
      .def(
          "get_many",
          [](KvCache &c, const std::vector<uint64_t> &keys,
             const py::list &bufs) {
            if (keys.size() != bufs.size())
              throw std::invalid_argument(
                  "keys and buffers must have the same length");
            auto kv = asKvBuffers(bufs);
            std::vector<KvCache::GetRequest> reqs;
            reqs.reserve(keys.size());
            for (size_t i = 0; i < keys.size(); ++i)
              reqs.push_back({keys[i], kv[i]});
            py::gil_scoped_release nogil;
            return c.get_many(reqs);
          },
          py::arg("keys"), py::arg("buffers"))
      .def("exists", &KvCache::exists, py::arg("key"), py::arg("pin") = false,
           py::call_guard<py::gil_scoped_release>())
      .def("remove", &KvCache::remove,
           py::call_guard<py::gil_scoped_release>());
}
