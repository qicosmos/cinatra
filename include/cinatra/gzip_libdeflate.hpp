#pragma once

#include <libdeflate.h>
#ifdef CINATRA_ENABLE_ISAL
#include <isa-l/igzip_lib.h>
#endif

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace cinatra::gzip_codec::detail {

// Whole-buffer compression is synchronous. No input/output or compressor
// pointer escapes this function, and every thread owns its compressor.
inline bool compress_small(std::string_view input, std::string &output,
                           int level) {
  if (level < -1 || level > 9) {
    return false;
  }
  std::less<const char *> less;
  if (!input.empty() && less(input.data(), output.data() + output.size() + 1) &&
      less(output.data(), input.data() + input.size())) {
    std::string owned(input);
    return compress_small(owned, output, level);
  }
#ifdef CINATRA_ENABLE_ISAL
  // A stateless deflate call consumes the entire input. Reuse only its
  // workspace. The caller limits this path to inputs below 16 KiB.
  if ((level == 1 || level == 2) && input.size() < 16384) {
    struct workspace {
      isal_zstream stream;
      alignas(64) uint8_t scratch[ISAL_DEF_LVL2_SMALL];
    };
    thread_local auto work = std::make_unique<workspace>();
    auto &stream = work->stream;
    isal_deflate_stateless_init(&stream);
    stream.gzip_flag = IGZIP_GZIP;
    stream.level = level;
    stream.level_buf = work->scratch;
    stream.level_buf_size = sizeof(work->scratch);
    stream.end_of_stream = 1;
    // ISA-L's C interface uses a mutable cursor even for read-only input.
    stream.next_in = reinterpret_cast<uint8_t *>(
        const_cast<char *>(input.empty() ? "" : input.data()));
    stream.avail_in = static_cast<uint32_t>(input.size());
    const auto pos = output.size();
    // Allow a stored block plus the gzip wrapper and trailer.
    const auto room = input.size() + 32;
    if (room > output.max_size() - pos) {
      return false;
    }
    output.resize(pos + room);
    stream.next_out = reinterpret_cast<uint8_t *>(output.data() + pos);
    stream.avail_out = static_cast<uint32_t>(room);
    if (isal_deflate_stateless(&stream) == COMP_OK) {
      output.resize(pos + stream.total_out);
      return true;
    }
    output.resize(pos);
  }
#endif
  struct compressor_slot {
    std::unique_ptr<libdeflate_compressor,
                    decltype(&libdeflate_free_compressor)>
        value{nullptr, libdeflate_free_compressor};
    int level = -2;
  };
  thread_local compressor_slot cached;
  const int requested = level == -1 ? 6 : level;
  if (!cached.value || cached.level != requested) {
    decltype(cached.value) replacement(libdeflate_alloc_compressor(requested),
                                       libdeflate_free_compressor);
    if (!replacement) {
      return false;
    }
    cached.value = std::move(replacement);
    cached.level = requested;
  }
  const auto prefix = output.size();
  const auto bound =
      libdeflate_gzip_compress_bound(cached.value.get(), input.size());
  if (bound > output.max_size() - prefix) {
    return false;
  }
  output.resize(prefix + bound);
  const auto bytes = libdeflate_gzip_compress(
      cached.value.get(), input.empty() ? "" : input.data(), input.size(),
      output.data() + prefix, bound);
  output.resize(prefix + bytes);
  return bytes != 0;
}

}  // namespace cinatra::gzip_codec::detail
