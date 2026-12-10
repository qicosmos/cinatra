#pragma once

#include <picotls.h>
#include <picotls/fusion.h>
#include <picotls/openssl.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <asio/buffer.hpp>
#include <asio/compose.hpp>
#include <asio/defer.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/ssl.hpp>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace cinatra::detail {

class picotls_socket_stream {
 public:
  using executor_type = asio::ip::tcp::socket::executor_type;
  using lowest_layer_type = asio::ip::tcp::socket::lowest_layer_type;

  static void attach_context(SSL_CTX *ssl_context, const char *cert_file) {
    auto state = std::make_unique<context>();
    auto *key = SSL_CTX_get0_privatekey(ssl_context);
    if (!key || ptls_openssl_init_sign_certificate(&state->signer, key) ||
        ptls_load_certificates(&state->tls, cert_file) ||
        !SSL_CTX_set_ex_data(ssl_context, context_slot(), state.get())) {
      throw std::runtime_error("cannot set up picotls server credentials");
    }
    state.release();
  }

  picotls_socket_stream(asio::ip::tcp::socket &socket,
                        asio::ssl::context &ssl_context)
      : socket_(socket),
        tls_(make_session(ssl_context.native_handle()), ptls_free) {}

  executor_type get_executor() noexcept { return socket_.get_executor(); }
  lowest_layer_type &lowest_layer() noexcept { return socket_.lowest_layer(); }
  bool has_pending_input() const noexcept { return plain_.size() != 0; }

  template <typename Token>
  auto async_handshake(asio::ssl::stream_base::handshake_type, Token &&token) {
    return asio::async_compose<Token, void(std::error_code)>(
        operation<kind::handshake>{*this}, token, socket_);
  }
  template <typename Buffers, typename Token>
  auto async_read_some(const Buffers &buffers, Token &&token) {
    return asio::async_compose<Token, void(std::error_code, size_t)>(
        operation<kind::read, Buffers>{*this, buffers}, token, socket_);
  }
  template <typename Buffers, typename Token>
  auto async_write_some(const Buffers &buffers, Token &&token) {
    return asio::async_compose<Token, void(std::error_code, size_t)>(
        operation<kind::write, Buffers>{*this, buffers}, token, socket_);
  }

 private:
  static constexpr size_t record_size = 16 * 1024;
  using socket_type = asio::ip::tcp::socket;
  enum class kind { handshake, read, write };
  struct no_buffers {};

  struct context {
    ptls_openssl_sign_certificate_t signer{};
    ptls_context_t tls{};
    ptls_cipher_suite_t aes128{
        ptls_openssl_aes128gcmsha256.id, &ptls_non_temporal_aes128gcm,
        ptls_openssl_aes128gcmsha256.hash, ptls_openssl_aes128gcmsha256.name};
    std::vector<ptls_cipher_suite_t *> suites;

    context() {
      tls.random_bytes = ptls_openssl_random_bytes;
      tls.get_time = &ptls_get_time;
      tls.key_exchanges = ptls_openssl_key_exchanges;
      tls.cipher_suites = ptls_openssl_cipher_suites;
      // Server preference: the fusion engine only implements AES-128, so put
      // it first and let every client that offers AES-128 negotiate it.
      static const bool fusion = ptls_fusion_is_supported_by_cpu() != 0;
      if (fusion) {
        // picotls follows the client's order, so offering the fusion suite
        // alone is what makes AES-128-GCM the negotiated one.
        ptls_fusion_can_aesni256 = 0;
        suites.push_back(&aes128);
        suites.push_back(nullptr);
        tls.cipher_suites = suites.data();
      }
      tls.sign_certificate = &signer.super;
    }

    ~context() {
      if (signer.key) {
        ptls_openssl_dispose_sign_certificate(&signer);
      }
      for (size_t i = 0; i < tls.certificates.count; ++i) {
        std::free(tls.certificates.list[i].base);
      }
      std::free(tls.certificates.list);
    }
  };

  static int context_slot() {
    static const int slot = SSL_CTX_get_ex_new_index(
        0, nullptr, nullptr, nullptr,
        [](void *, void *ptr, CRYPTO_EX_DATA *, int, long, void *) {
          delete static_cast<context *>(ptr);
        });
    if (slot < 0) {
      throw std::runtime_error("cannot allocate TLS context slot");
    }
    return slot;
  }

  static ptls_t *make_session(SSL_CTX *ssl_context) {
    auto *state = static_cast<context *>(
        SSL_CTX_get_ex_data(ssl_context, context_slot()));
    auto *session = state ? ptls_server_new(&state->tls) : nullptr;
    if (!session) {
      throw std::runtime_error("cannot create picotls server session");
    }
    return session;
  }

  struct tls_buffer {
    inline static unsigned char empty_buffer = 0;
    ptls_buffer_t data{};
    size_t cursor = 0;

    tls_buffer() { ptls_buffer_init(&data, &empty_buffer, 0); }
    tls_buffer(const tls_buffer &) = delete;
    tls_buffer(tls_buffer &&rhs) noexcept : data(rhs.data), cursor(rhs.cursor) {
      ptls_buffer_init(&rhs.data, &empty_buffer, 0);
      rhs.cursor = 0;
    }
    ~tls_buffer() { ptls_buffer_dispose(&data); }

    size_t size() const { return data.off - cursor; }
    void consume(size_t n) {
      cursor += n;
      if (cursor == data.off) {
        ptls_buffer_dispose(&data);
        ptls_buffer_init(&data, &empty_buffer, 0);
        cursor = 0;
      }
    }
  };

  static std::error_code io_error() { return {errno, std::system_category()}; }

  static std::error_code protocol_error() {
    return std::make_error_code(std::errc::protocol_error);
  }

  std::error_code receive(tls_buffer &output) {
    std::array<uint8_t, record_size + 256> encrypted;
    ssize_t count;
    do {
      count = ::recv(socket_.native_handle(), encrypted.data(),
                     encrypted.size(), MSG_DONTWAIT);
    } while (count < 0 && errno == EINTR);
    if (count < 0) {
      return io_error();
    }
    if (count == 0) {
      return asio::error::eof;
    }
    size_t pos = 0;
    while (pos < static_cast<size_t>(count)) {
      size_t consumed = static_cast<size_t>(count) - pos;
      if (!handshake_done_) {
        const auto result =
            ptls_handshake(tls_.get(), &output.data, encrypted.data() + pos,
                           &consumed, nullptr);
        if (result == 0) {
          handshake_done_ = true;
        }
        else if (result != PTLS_ERROR_IN_PROGRESS) {
          return protocol_error();
        }
      }
      else {
        const auto result = ptls_receive(tls_.get(), &plain_.data,
                                         encrypted.data() + pos, &consumed);
        if (result) {
          return result == PTLS_ALERT_CLOSE_NOTIFY ? asio::error::eof
                                                   : protocol_error();
        }
      }
      if (!consumed) {
        return protocol_error();
      }
      pos += consumed;
    }
    return {};
  }

  std::error_code flush(tls_buffer &output) {
    while (output.size()) {
      const auto count =
          ::send(socket_.native_handle(), output.data.base + output.cursor,
                 output.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count < 0) {
        return io_error();
      }
      if (!count) {
        return asio::error::broken_pipe;
      }
      output.consume(static_cast<size_t>(count));
    }
    return {};
  }

  template <typename Buffers>
  std::error_code encrypt(const Buffers &buffers, tls_buffer &output,
                          size_t &count) {
    count = std::min(record_size, asio::buffer_size(buffers));
    if (!count) {
      return {};
    }
    auto first = asio::const_buffer(*asio::buffer_sequence_begin(buffers));
    if (first.size() >= count) {
      if (!ptls_send(tls_.get(), &output.data, first.data(), count)) {
        return {};
      }
    }
    else {
      std::array<uint8_t, record_size> plain;
      asio::buffer_copy(asio::buffer(plain.data(), count), buffers);
      if (!ptls_send(tls_.get(), &output.data, plain.data(), count)) {
        return {};
      }
    }
    return protocol_error();
  }

  template <kind Kind, typename Buffers = no_buffers>
  struct operation {
    picotls_socket_stream &stream;
    [[no_unique_address]] Buffers buffers{};
    tls_buffer output;
    size_t transferred = 0;
    enum class phase { start, running, complete };
    phase state = phase::start;
    bool encrypted = false;
    std::error_code completed_error;

    template <typename Self>
    void operator()(Self &self, std::error_code ec = {}) {
      if (state == phase::complete) {
        complete(self, completed_error);
        return;
      }
      const bool initial = state == phase::start;
      if (initial) {
        state = phase::running;
        static const bool inline_io =
            std::getenv("CINATRA_DIAG_INLINE_TLS") != nullptr;
        const auto executor = stream.get_executor();
        const auto *context_executor =
            executor.template target<asio::io_context::executor_type>();
        if (!inline_io || !context_executor ||
            !context_executor->running_in_this_thread()) {
          asio::post(executor, std::move(self));
          return;
        }
      }

      while (!ec) {
        if (!stream.socket_.is_open()) {
          ec = asio::error::bad_descriptor;
          break;
        }
        if constexpr (Kind == kind::write) {
          if (!encrypted) {
            encrypted = true;
            ec = stream.encrypt(buffers, output, transferred);
            if (ec) {
              break;
            }
          }
        }
        if constexpr (Kind != kind::read) {
          ec = stream.flush(output);
          if (would_block(ec)) {
            stream.socket_.async_wait(socket_type::wait_write, std::move(self));
            return;
          }
          if (ec) {
            break;
          }
        }

        if constexpr (Kind == kind::write) {
          break;
        }
        else if constexpr (Kind == kind::handshake) {
          if (stream.handshake_done_) {
            break;
          }
        }
        else {
          if (stream.plain_.size() || asio::buffer_size(buffers) == 0) {
            transferred = asio::buffer_copy(
                buffers,
                asio::buffer(stream.plain_.data.base + stream.plain_.cursor,
                             stream.plain_.size()));
            stream.plain_.consume(transferred);
            break;
          }
        }
        ec = stream.receive(output);
        if (would_block(ec)) {
          stream.socket_.async_wait(socket_type::wait_read, std::move(self));
          return;
        }
      }

      if (initial) {
        state = phase::complete;
        completed_error = ec;
        if constexpr (Kind == kind::write) {
          asio::defer(stream.get_executor(), std::move(self));
        }
        else {
          asio::post(stream.get_executor(), std::move(self));
        }
        return;
      }
      complete(self, ec);
    }

    template <typename Self>
    void complete(Self &self, std::error_code ec) {
      if constexpr (Kind == kind::handshake) {
        self.complete(ec);
      }
      else {
        self.complete(ec, ec ? 0 : transferred);
      }
    }

    static bool would_block(const std::error_code &error) {
      return error == std::errc::resource_unavailable_try_again ||
             error == std::errc::operation_would_block;
    }
  };

  socket_type &socket_;
  std::unique_ptr<ptls_t, decltype(&ptls_free)> tls_;
  tls_buffer plain_;
  bool handshake_done_ = false;
};

}  // namespace cinatra::detail
