#pragma once
#include <async_simple/Executor.h>
#include <async_simple/coro/SyncAwait.h>

#include <array>
#include <asio/buffer.hpp>
#include <iterator>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

#include "asio/dispatch.hpp"
#include "asio/streambuf.hpp"
#include "async_simple/coro/Lazy.h"
#include "cinatra/cinatra_log_wrapper.hpp"
#include "cinatra/response_cv.hpp"
#include "cookie.hpp"
#include "coro_http_request.hpp"
#include "coro_http_router.hpp"
#include "define.h"
#include "http_header_matcher.hpp"
#include "http_parser.hpp"
#include "multipart.hpp"
#include "session_manager.hpp"
#include "sha1.hpp"
#include "string_resize.hpp"
#include "websocket.hpp"
#ifdef CINATRA_ENABLE_GZIP
#include "gzip.hpp"
#endif
#include "ylt/coro_io/coro_file.hpp"
#include "ylt/coro_io/coro_io.hpp"
#if defined(CINATRA_ENABLE_SSL) && defined(CINATRA_OPENSSL_SOCKET_BIO)
#include "socket_tls_stream.hpp"
#ifdef CINATRA_PICOTLS_TLS
#include "picotls_socket_stream.hpp"
#endif
#endif

namespace cinatra {
struct websocket_result {
  std::error_code ec;
  ws_frame_type type;
  std::string_view data;
  bool eof;
};

class coro_http_connection
    : public std::enable_shared_from_this<coro_http_connection> {
 public:
  template <typename executor_t>
  coro_http_connection(executor_t *executor, asio::ip::tcp::socket socket,
                       coro_http_router &router, bool default_headers = true)
      : executor_(executor),
        socket_(std::move(socket)),
        router_(router),
        request_(parser_, this),
        response_(this, default_headers) {}

  ~coro_http_connection() { close(); }

#ifdef CINATRA_ENABLE_SSL
  static std::shared_ptr<asio::ssl::context> make_ssl_context(
      const std::string &cert_file, const std::string &key_file,
      std::string passwd) {
    unsigned long ssl_options = asio::ssl::context::default_workarounds |
                                asio::ssl::context::no_sslv2 |
                                asio::ssl::context::single_dh_use;
    auto context =
        std::make_shared<asio::ssl::context>(asio::ssl::context::sslv23);
    context->set_options(ssl_options);
    if (!passwd.empty()) {
      context->set_password_callback([pwd = std::move(passwd)](auto, auto) {
        return pwd;
      });
    }

    std::error_code ec;
    if (fs::exists(cert_file, ec)) {
      context->use_certificate_chain_file(cert_file);
    }
    if (fs::exists(key_file, ec)) {
      context->use_private_key_file(key_file, asio::ssl::context::pem);
    }
#ifdef CINATRA_PICOTLS_TLS
    detail::picotls_socket_stream::attach_context(context->native_handle(),
                                                  cert_file.c_str());
#endif
    return context;
  }

  bool init_ssl(const std::string &cert_file, const std::string &key_file,
                std::string passwd) {
    try {
      return init_ssl(make_ssl_context(cert_file, key_file, std::move(passwd)));
    } catch (const std::exception &e) {
      CINATRA_LOG_ERROR << "init ssl failed, reason: " << e.what();
      return false;
    }
  }

  bool init_ssl(std::shared_ptr<asio::ssl::context> context) {
    if (!context) {
      return false;
    }
    try {
      ssl_ctx_ = std::move(context);
      ssl_stream_ = std::make_unique<server_tls_stream>(socket_, *ssl_ctx_);
      use_ssl_ = true;
    } catch (const std::exception &e) {
      CINATRA_LOG_ERROR << "init ssl failed, reason: " << e.what();
      return false;
    }
    return true;
  }
#endif

  async_simple::coro::Lazy<void> start() {
#ifdef CINATRA_ENABLE_SSL
    bool has_shake = false;
#endif
#if defined(CINATRA_ENABLE_SSL) && defined(CINATRA_TLS_BUFFERING)
    const bool use_tls_buffering = use_ssl_;
#else
    constexpr bool use_tls_buffering = false;
#endif
    if (use_tls_buffering) {
      constexpr size_t tls_record_size = 16 * 1024;
      head_buf_.prepare(tls_record_size);
      head_buf_.commit(0);
    }
    while (true) {
#ifdef CINATRA_ENABLE_SSL
      if (use_ssl_ && !has_shake) {
        auto ec = co_await coro_io::async_handshake(
            ssl_stream_, asio::ssl::stream_base::server);
        if (ec) {
          CINATRA_LOG_ERROR << "handle_shake error: " << ec.message();
          close();
          break;
        }

        has_shake = true;
      }
#endif
      bool header_too_large = false;
      detail::bounded_http_header_matcher matcher{
          &head_buf_, max_http_header_size_, &header_too_large};
      std::error_code ec;
      size_t size = 0;
      if (plain_socket() && head_buf_.size() == 0) {
        // Read into the streambuf's existing storage. A short request needs
        // neither the dynamic-buffer growth nor the nested read_until frame.
        set_last_time();
        coro_io::callback_awaitor<std::pair<std::error_code, size_t>> read;
        std::tie(ec, size) = co_await read.await_resume([&](auto handler) {
          socket_.async_read_some(head_buf_.prepare(head_buf_.capacity()),
                                  [handler](std::error_code error, size_t n) {
                                    handler.set_value_then_resume(error, n);
                                  });
        });
        head_buf_.commit(size);
      }
      if (!ec && !match_buffered_header(matcher, size)) {
        std::tie(ec, size) = co_await async_read_until(head_buf_, matcher);
      }
      if (header_too_large || ec == asio::error::not_found) {
        CINATRA_LOG_WARNING << "http header too large (> "
                            << max_http_header_size_ << " bytes)";
        response_.set_status_and_content(
            status_type::request_header_fields_too_large,
            "request header too large");
        co_await reply();
        close();
        break;
      }
      if (ec) {
        if (ec != asio::error::eof) {
          CINATRA_LOG_WARNING << "read http header error: " << ec.message();
        }
        close();
        break;
      }

      const char *data_ptr = asio::buffer_cast<const char *>(head_buf_.data());
      int head_len = parser_.parse_request(data_ptr, size, 0);
      if (head_len <= 0) {
        CINATRA_LOG_ERROR << "parse http header error";
        response_.set_status_and_content(status_type::bad_request,
                                         "invalid http protocol");
        co_await reply();
        close();
        break;
      }

      if (parser_.body_len() > max_http_body_len_ || parser_.body_len() < 0)
          [[unlikely]] {
        CINATRA_LOG_ERROR << "invalid http content length: "
                          << parser_.body_len();
        response_.set_status_and_content(status_type::bad_request,
                                         "invalid http content length");
        co_await reply();
        close();
        break;
      }

      head_buf_.consume(size);
      keep_alive_ = check_keep_alive();

      auto type = request_.get_content_type();
      std::string_view buffered_body;

      if (type != content_type::chunked && type != content_type::multipart) {
        size_t body_len = (size_t)parser_.body_len();
        if (body_len == 0) {
          if (parser_.method() == "GET"sv) {
            if (request_.is_upgrade()) {
#ifdef CINATRA_ENABLE_GZIP
              if (request_.is_support_compressed()) {
                is_client_ws_compressed_ = true;
              }
              else {
                is_client_ws_compressed_ = false;
              }
#endif
              // Create the codec before handing an upgraded socket to user
              // code.
              ws_state();
              build_ws_handshake_head();
              bool ok = co_await reply(true);  // response ws handshake
              if (!ok) {
                close();
                break;
              }
              response_.set_delay(true);
            }
          }
        }
        else if (body_len <= head_buf_.size()) {
          if (body_len > 0) {
            auto data_ptr = asio::buffer_cast<const char *>(head_buf_.data());
            if (use_tls_buffering) {
              // The connection owns this storage until routing and reply
              // finish.
              buffered_body = {data_ptr, body_len};
            }
            else {
              detail::resize(body_, body_len);
              memcpy(body_.data(), data_ptr, body_len);
            }
            head_buf_.consume(body_len);
          }
        }
        else {
          size_t part_size = head_buf_.size();
          size_t size_to_read = body_len - part_size;
          auto data_ptr = asio::buffer_cast<const char *>(head_buf_.data());
          detail::resize(body_, body_len);
          memcpy(body_.data(), data_ptr, part_size);
          head_buf_.consume(part_size);

          auto [ec, size] = co_await async_read(
              asio::buffer(body_.data() + part_size, size_to_read),
              size_to_read);
          if (ec) {
            CINATRA_LOG_ERROR << "async_read error: " << ec.message();
            close();
            break;
          }
        }
      }

      std::string_view key = {
          parser_.method().data(),
          parser_.method().length() + 1 + parser_.url().length()};

      std::string decode_key;
      if (parser_.url().find('%') != std::string_view::npos) {
        decode_key = code_utils::url_decode(key);
        key = decode_key;
      }

      if (!buffered_body.empty() || !body_.empty()) {
        request_.set_body_view(
            buffered_body.empty() ? std::string_view(body_) : buffered_body,
            type);
        if (parser_.parameter_limit_exceeded()) [[unlikely]] {
          CINATRA_LOG_WARNING << "too many form fields";
          response_.set_status_and_content(
              status_type::request_entity_too_large, "too many form fields");
          co_await reply();
          close();
          break;
        }
      }

      if (auto handler = router_.get_handler(key)) {
        router_.route(handler, request_, response_, key);
      }
      else if (auto coro_handler = router_.get_coro_handler(key)) {
        co_await router_.route_coro(coro_handler, request_, response_, key);
      }
      else {
        // A coroutine lambda may refer to its own captures until it returns.
        // Keep the selected callable alive across suspension.
        coro_handler_type selected;
        if (!route_radix(selected)) {
          co_await route_fallback(key);
        }
        else if (selected) {
          co_await selected(request_, response_);
        }
      }

      if (!response_.get_delay()) {
        if (head_buf_.size()) {
          if (type == content_type::multipart ||
              type == content_type::chunked) {
            if (response_.content().empty())
              response_.set_status_and_content(
                  status_type::not_implemented,
                  "mutipart handler not implemented or incorrect implemented");
            co_await reply();
            close();
            CINATRA_LOG_ERROR
                << "mutipart handler not implemented or incorrect implemented"
                << ec.message();
            break;
          }
          else if (parser_.method()[0] != 'G' && parser_.method()[0] != 'H') {
            // handle pipeling, only support GET and HEAD method now.
            response_.set_status_and_content(status_type::method_not_allowed,
                                             "method not allowed");
            co_await reply();
            head_buf_.consume(head_buf_.size());
          }
          else if (!co_await reply_pipelined()) {
            co_return;
          }
        }
        else {
          handle_session_for_response();
          if (multi_buf_ || !plain_socket()) {
            co_await reply();
          }
          else if (!try_write_reply()) {
            co_await reply(false);
          }
        }
      }

      if (type == content_type::multipart && !multipart_body_finished_) {
        keep_alive_ = false;
      }

      if (!keep_alive_) {
        // now in io thread, so can close socket immediately.
        close();
      }

      response_.clear();
      request_.clear();
      buffers_.clear();
      body_.clear();
      resp_str_.clear();
      multipart_body_finished_ = false;
      multi_buf_ = true;
      if (need_shrink_every_time_) {
        body_.shrink_to_fit();
      }
    }

    if (head_buf_.size()) {
      head_buf_.consume(head_buf_.size());
    }
  }

  async_simple::coro::Lazy<bool> reply(bool need_to_bufffer = true) {
    std::error_code ec;
    size_t size;
    if (need_to_bufffer) {
      prepare_reply();
    }
    if (multi_buf_) {
      std::tie(ec, size) = co_await async_write(buffers_);
    }
    else {
      std::tie(ec, size) = co_await async_write(asio::buffer(resp_str_));
    }

    if (ec) {
      CINATRA_LOG_ERROR << "async_write error: " << ec.message();
      close();
      co_return false;
    }

    co_return true;
  }

  std::string local_address() {
    std::string addr;
    set_address_impl(addr, false);
    return addr;
  }

  std::string remote_address() {
    if (!remote_addr_.empty()) {
      return remote_addr_;
    }
    set_address_impl(remote_addr_);
    return remote_addr_;
  }

  size_t available() {
    std::error_code ec{};
    return socket_.available(ec);
  }

  void set_multi_buf(bool r) { multi_buf_ = r; }

  void set_default_handler(
      std::function<async_simple::coro::Lazy<void>(
          coro_http_request &, coro_http_response &)> &handler) {
    default_handler_ = handler;
  }

  void set_max_http_body_size(int64_t max_size) {
    max_http_body_len_ = max_size;
  }

  void set_max_http_header_size(size_t max_size) {
    max_http_header_size_ = max_size;
  }

#ifdef INJECT_FOR_HTTP_SEVER_TEST
  asio::streambuf &header_buffer_for_test() { return head_buf_; }

  void set_write_failed_forever(bool r) { write_failed_forever_ = r; }

  void set_read_failed_forever(bool r) { read_failed_forever_ = r; }
#endif

  async_simple::coro::Lazy<bool> write_data(std::string_view message) {
    std::vector<asio::const_buffer> buffers;
    buffers.push_back(asio::buffer(message));
    auto [ec, _] = co_await async_write(buffers);
    if (ec) {
      CINATRA_LOG_ERROR << "async_write error: " << ec.message();
      close();
      co_return false;
    }

    co_return true;
  }

  async_simple::coro::Lazy<bool> begin_chunked() {
    response_.set_delay(true);
    response_.set_status(status_type::ok);
    co_return co_await reply();
  }

  async_simple::coro::Lazy<bool> write_chunked(std::string_view chunked_data,
                                               bool eof = false) {
    response_.set_delay(true);
    buffers_.clear();
    to_chunked_buffers(buffers_, chunk_size_str_, chunked_data, eof);
    co_return co_await reply(false);
  }

  async_simple::coro::Lazy<bool> end_chunked() {
    co_return co_await write_chunked("", true);
  }

  async_simple::coro::Lazy<bool> begin_sse() {
    response_.set_format_type(format_type::chunked);
    response_.add_header("Content-Type", "text/event-stream");
    response_.add_header("Cache-Control", "no-cache");
    response_.add_header("Connection", "keep-alive");
    co_return co_await begin_chunked();
  }

  async_simple::coro::Lazy<bool> write_sse_event(sse_event event) {
    sse_payload_ = serialize_sse_event(event);
    return write_sse_payload();
  }

  async_simple::coro::Lazy<bool> write_sse_data(std::string data) {
    sse_payload_ = serialize_sse_event(sse_event{.data = std::move(data)});
    return write_sse_payload();
  }

  async_simple::coro::Lazy<bool> write_sse_comment(std::string comment) {
    sse_payload_.clear();
    append_sse_field(sse_payload_, "", comment, true);
    sse_payload_.append(CRCF);
    return write_sse_payload();
  }

  async_simple::coro::Lazy<bool> end_sse() { co_return co_await end_chunked(); }

  async_simple::coro::Lazy<bool> begin_multipart(
      std::string_view boundary = "", std::string_view content_type = "") {
    response_.set_delay(true);
    response_.set_status(status_type::ok);
    if (boundary.empty()) {
      boundary = BOUNDARY;
    }
    if (content_type.empty()) {
      content_type = "multipart/form-data";
    }

    std::string str{content_type};
    str.append("; ").append("boundary=").append(boundary);
    response_.add_header("Content-Type", str);
    response_.set_boundary(boundary);
    co_return co_await reply();
  }

  async_simple::coro::Lazy<bool> write_multipart(
      std::string_view part_data, std::string_view content_type) {
    response_.set_delay(true);
    buffers_.clear();
    std::string part_head = "--";
    part_head.append(response_.get_boundary()).append(CRCF);
    part_head.append("Content-Type: ").append(content_type).append(CRCF);
    part_head.append("Content-Length: ")
        .append(std::to_string(part_data.size()))
        .append(TWO_CRCF);

    buffers_.push_back(asio::buffer(part_head));
    buffers_.push_back(asio::buffer(part_data));
    buffers_.push_back(asio::buffer(CRCF));

    auto [ec, _] = co_await async_write(buffers_);
    co_return !ec;
  }

  async_simple::coro::Lazy<bool> end_multipart() {
    response_.set_delay(true);
    buffers_.clear();
    std::string multipart_end = "--";
    multipart_end.append(response_.get_boundary()).append("--").append(CRCF);
    auto [ec, _] = co_await async_write(asio::buffer(multipart_end));
    co_return !ec;
  }

  // On the connection executor, consume one complete buffered chunk.
  // A false result leaves all bytes and the result untouched for read_chunked.
  // As with read_chunked, copy the view before the next read.
  bool try_read_chunked(chunked_result &result) {
    auto &buffer =
        chunked_buf_ && chunked_buf_->size() ? *chunked_buf_ : head_buf_;
    const auto bytes = buffer.data();
    std::string_view input(static_cast<const char *>(bytes.data()),
                           bytes.size());
    const auto line = input.find(CRCF);
    if (line == std::string_view::npos) {
      return false;
    }
    size_t size;
    const auto end = input.data() + line;
    const auto [ptr, ec] = std::from_chars(input.data(), end, size, 16);
    if (ec != std::errc{} || ptr != end) {
      return false;
    }
    input.remove_prefix(line + CRCF.size());
    if (size > input.size() || !input.substr(size).starts_with(CRCF)) {
      return false;
    }
    // Leave trailers and any bytes following the last chunk to the stream
    // reader, which owns the end-of-body policy.
    if (size == 0 && input.size() != CRCF.size()) {
      return false;
    }
    result = {{}, size == 0, input.substr(0, size)};
    buffer.consume(line + CRCF.size() + size + CRCF.size());
    return true;
  }

  async_simple::coro::Lazy<chunked_result> read_chunked() {
    auto &chunked_buf = get_chunked_buffer();
    if (head_buf_.size() > 0) {
      const char *data_ptr = asio::buffer_cast<const char *>(head_buf_.data());
      chunked_buf.sputn(data_ptr, head_buf_.size());
      head_buf_.consume(head_buf_.size());
    }

    chunked_result result{};
    std::error_code ec{};
    size_t size = 0;

    auto buffered = asio::buffer_cast<const char *>(chunked_buf.data());
    auto line_end = std::string_view(buffered, chunked_buf.size()).find(CRCF);
    if (line_end != std::string_view::npos) {
      size = line_end + CRCF.size();
    }
    else {
      std::tie(ec, size) = co_await async_read_until(chunked_buf, CRCF);
    }
    if (ec) {
      result.ec = ec;
      close();
      co_return result;
    }

    size_t buf_size = chunked_buf.size();
    size_t additional_size = buf_size - size;
    const char *data_ptr = asio::buffer_cast<const char *>(chunked_buf.data());
    std::string_view size_str(data_ptr, size - CRCF.size());
    size_t chunk_size;
    auto [ptr, err] = std::from_chars(
        size_str.data(), size_str.data() + size_str.size(), chunk_size, 16);
    if (err != std::errc{}) {
      CINATRA_LOG_ERROR << "bad chunked size";
      result.ec = std::make_error_code(std::errc::invalid_argument);
      co_return result;
    }

    chunked_buf.consume(size);

    if (additional_size < size_t(chunk_size + 2)) {
      // not a complete chunk, read left chunk data.
      size_t size_to_read = chunk_size + 2 - additional_size;
      if (std::tie(ec, size) = co_await async_read(chunked_buf, size_to_read);
          ec) {
        result.ec = ec;
        close();
        co_return result;
      }
    }

    if (chunk_size == 0) {
      // all finished, no more data
      chunked_buf.consume(chunked_buf.size());
      result.eof = true;
      co_return result;
    }

    data_ptr = asio::buffer_cast<const char *>(chunked_buf.data());
    result.data = std::string_view{data_ptr, (size_t)chunk_size};
    chunked_buf.consume(chunk_size + CRCF.size());

    co_return result;
  }

  // Disable to batch data frames already in the read buffer. Reads flush before
  // waiting for more input; control frames and full buffers also flush. As with
  // immediate writes, serialize reads/writes on the connection's executor.
  void set_websocket_auto_flush(bool enabled) { ws_auto_flush_ = enabled; }

  async_simple::coro::Lazy<std::error_code> flush_websocket() {
    if (!websocket_ || websocket_->pending.empty()) {
      co_return std::error_code{};
    }
    auto &pending = websocket_->pending;
    auto [ec, size] = co_await async_write(asio::buffer(pending));
    pending.clear();
    co_return ec;
  }

  async_simple::coro::Lazy<std::error_code> write_websocket(
      std::string_view msg, opcode op = opcode::text, bool eof = true) {
    bool compressed = false;
#ifdef CINATRA_ENABLE_GZIP
    std::string dest_buf;
    if (is_client_ws_compressed_ && msg.size() > 0) {
      if (!cinatra::gzip_codec::deflate(msg, dest_buf)) {
        CINATRA_LOG_ERROR << "compress data error, data: " << msg;
        co_return std::make_error_code(std::errc::protocol_error);
      }

      msg = dest_buf;
      compressed = true;
    }
#endif
    auto &state = ws_state();
    auto header =
        state.codec.encode_ws_header(msg.size(), op, eof, compressed, false);
    auto frame_size = header.size() + msg.size();
    bool buffer_frame = !ws_auto_flush_ && static_cast<uint8_t>(op) < 0x8 &&
                        msg.size() <= websocket_write_size - header.size();
    if (!state.pending.empty() &&
        (!buffer_frame ||
         state.pending.size() + frame_size > websocket_write_size)) {
      if (auto ec = co_await flush_websocket(); ec) {
        co_return ec;
      }
    }
    if (buffer_frame) {
      // Both the encoder's reused header and the caller's payload may change
      // before flush. Keep their bytes in bounded, connection-owned storage.
      state.pending.append(header);
      state.pending.append(msg);
      co_return std::error_code{};
    }
    std::array<asio::const_buffer, 2> buffers{asio::buffer(header),
                                              asio::buffer(msg)};
    auto [ec, sz] = co_await async_write(buffers);
    co_return ec;
  }

  async_simple::coro::Lazy<websocket_result> read_websocket() {
    std::error_code ec;
    if (head_buf_.size() < SHORT_HEADER) {
      ec = co_await read_websocket_buffer(SHORT_HEADER);
    }
    websocket_result result{ec};
    if (ec) {
      close();
      co_return result;
    }

    auto &codec = ws_state().codec;
    while (true) {
      const char *data_ptr = asio::buffer_cast<const char *>(head_buf_.data());
      auto status = codec.parse_header(data_ptr, codec.len_bytes());
      if (status == ws_header_status::complete) {
        head_buf_.consume(codec.len_bytes());
        codec.reset_len_bytes();
        std::span<char> payload{};
        auto payload_length = codec.payload_length();

        if (max_part_size_ != 0 && payload_length > max_part_size_) {
          std::string close_reason = "message_too_big";
          std::string close_msg = codec.format_close_payload(
              close_code::too_big, close_reason.data(), close_reason.size());
          co_await write_websocket(close_msg, opcode::close);
          close();
          result.ec = std::error_code(asio::error::message_size,
                                      asio::error::get_system_category());
          break;
        }

        if (payload_length > 0) {
          // Prefetch small frames, but read large payloads directly into their
          // owner rather than growing the bounded read-ahead buffer.
          if (head_buf_.size() < payload_length &&
              payload_length <= websocket_read_size &&
              payload_length <= head_buf_.max_size()) {
            if (auto ec = co_await read_websocket_buffer(payload_length); ec) {
              close();
              result.ec = ec;
              break;
            }
          }
          detail::resize(body_, payload_length);
          auto buffered = std::min(payload_length, head_buf_.size());
          if (buffered > 0) {
            asio::buffer_copy(asio::buffer(body_.data(), buffered),
                              head_buf_.data(), buffered);
            head_buf_.consume(buffered);
          }
          if (buffered < payload_length) {
            if (auto ec = co_await flush_websocket(); ec) {
              close();
              result.ec = ec;
              break;
            }
            auto remaining = payload_length - buffered;
            auto [ec, read_sz] = co_await async_read(
                asio::buffer(body_.data() + buffered, remaining), remaining);
            if (ec) {
              close();
              result.ec = ec;
              break;
            }
          }
          payload = body_;
        }

        ws_frame_type type = codec.parse_payload(payload);

        switch (type) {
          case cinatra::ws_frame_type::WS_ERROR_FRAME:
            close();
            result.ec = std::make_error_code(std::errc::protocol_error);
            break;
          case cinatra::ws_frame_type::WS_OPENING_FRAME:
            continue;
          case ws_frame_type::WS_INCOMPLETE_TEXT_FRAME:
          case ws_frame_type::WS_INCOMPLETE_BINARY_FRAME:
            result.eof = false;
            result.data = {payload.data(), payload.size()};
            break;
          case cinatra::ws_frame_type::WS_TEXT_FRAME:
          case cinatra::ws_frame_type::WS_BINARY_FRAME: {
#ifdef CINATRA_ENABLE_GZIP
            if (!gzip_compress(payload, result)) {
              break;
            }
#endif
            result.eof = true;
            result.data = {payload.data(), payload.size()};
          } break;
          case cinatra::ws_frame_type::WS_CLOSE_FRAME: {
#ifdef CINATRA_ENABLE_GZIP
            if (!gzip_compress(payload, result)) {
              break;
            }
#endif
            close_frame close_frame =
                codec.parse_close_payload(payload.data(), payload.size());
            result.eof = true;
            result.data = {close_frame.message, close_frame.length};

            std::string close_msg = codec.format_close_payload(
                close_code::normal, close_frame.message, close_frame.length);

            co_await write_websocket(close_msg, opcode::close);
            close();
          } break;
          case cinatra::ws_frame_type::WS_PING_FRAME: {
            result.data = {payload.data(), payload.size()};
            auto ec = co_await write_websocket(result.data, opcode::pong);
            if (ec) {
              close();
              result.ec = ec;
            }
          } break;
          case cinatra::ws_frame_type::WS_PONG_FRAME: {
            result.data = {payload.data(), payload.size()};
            auto ec = co_await write_websocket(result.data, opcode::ping);
            result.ec = ec;
          } break;
          default:
            break;
        }

        result.type = type;
        co_return result;
      }
      else if (status == ws_header_status::incomplete) {
        if (head_buf_.size() < size_t(codec.len_bytes())) {
          auto ec = co_await read_websocket_buffer(codec.len_bytes());
          if (ec) {
            close();
            result.ec = ec;
            break;
          }
        }
        continue;
      }
      else {
        close();
        result.ec = std::make_error_code(std::errc::protocol_error);
        co_return result;
      }
    }

    co_return result;
  }

#ifdef CINATRA_ENABLE_GZIP
  bool gzip_compress(std::span<char> &payload, websocket_result &result) {
    if (is_client_ws_compressed_) {
      auto &inflated = ws_state().inflated;
      inflated.clear();
      if (!cinatra::gzip_codec::inflate({payload.data(), payload.size()},
                                        inflated)) {
        CINATRA_LOG_ERROR << "compress data error";
        result.ec = std::make_error_code(std::errc::protocol_error);
        return false;
      }
      payload = inflated;
    }
    return true;
  }
#endif

  auto &tcp_socket() { return socket_; }

  void set_quit_callback(std::function<void(const uint64_t &conn_id)> callback,
                         uint64_t conn_id) {
    quit_cb_ = std::move(callback);
    conn_id_ = conn_id;
  }

  void set_ws_max_size(uint64_t max_size) { max_part_size_ = max_size; }

  void set_shrink_to_fit(bool r) {
    need_shrink_every_time_ = r;
    response_.set_shrink_to_fit(r);
  }

  void set_server_header(bool enabled) {
    response_.set_default_server_header(enabled);
  }

#ifdef INJECT_FOR_HTTP_SEVER_TEST
  async_simple::coro::Lazy<std::pair<std::error_code, size_t>>
  async_write_failed() {
    co_return std::make_pair(std::make_error_code(std::errc::io_error), 0);
  }

  async_simple::coro::Lazy<std::pair<std::error_code, size_t>>
  async_read_failed() {
    co_return std::make_pair(std::make_error_code(std::errc::io_error), 0);
  }
#endif

  template <typename AsioBuffer>
  async_simple::coro::Lazy<std::pair<std::error_code, size_t>> async_read(
      AsioBuffer &&buffer, size_t size_to_read) noexcept {
#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (read_failed_forever_) {
      return async_read_failed();
    }
#endif
    set_last_time();
#ifdef CINATRA_ENABLE_SSL
    if (use_ssl_) {
      return coro_io::async_read(*ssl_stream_, buffer, size_to_read);
    }
    else {
#endif
      return coro_io::async_read(socket_, buffer, size_to_read);
#ifdef CINATRA_ENABLE_SSL
    }
#endif
  }

  template <typename AsioBuffer>
  async_simple::coro::Lazy<std::pair<std::error_code, size_t>> async_write(
      AsioBuffer &&buffer) {
#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (write_failed_forever_) {
      return async_write_failed();
    }
#endif
    set_last_time();
#ifdef CINATRA_ENABLE_SSL
    if (use_ssl_) {
      return coro_io::async_write(*ssl_stream_, buffer);
    }
    else {
#endif
      return async_write_optimistic<AsioBuffer>(
          std::forward<AsioBuffer>(buffer));
#ifdef CINATRA_ENABLE_SSL
    }
#endif
  }

  template <typename AsioBuffer, typename Delimiter>
  async_simple::coro::Lazy<std::pair<std::error_code, size_t>> async_read_until(
      AsioBuffer &buffer, const Delimiter &delim) noexcept {
    set_last_time();
#ifdef CINATRA_ENABLE_SSL
    if (use_ssl_) {
      return coro_io::async_read_until(*ssl_stream_, buffer, delim);
    }
    else {
#endif
      return coro_io::async_read_until(socket_, buffer, delim);
#ifdef CINATRA_ENABLE_SSL
    }
#endif
  }

  void set_last_time() {
    if (checkout_timeout_) {
      last_rwtime_ = std::chrono::system_clock::now();
    }
  }

  std::chrono::system_clock::time_point get_last_rwtime() {
    return last_rwtime_;
  }

  auto get_executor() { return executor_; }

  void close(bool need_cb = true) {
    if (has_closed_) {
      return;
    }

    asio::dispatch(socket_.get_executor(),
                   [this, need_cb, self = shared_from_this()] {
                     std::error_code ec;
                     socket_.shutdown(asio::socket_base::shutdown_both, ec);
                     socket_.close(ec);
                     if (need_cb && quit_cb_) {
                       quit_cb_(conn_id_);
                     }
                     has_closed_ = true;
                   });
  }

  uint64_t conn_id() const { return conn_id_; }

  bool has_closed() const { return has_closed_; }

  void set_check_timeout(bool r) { checkout_timeout_ = r; }

  void handle_session_for_response() {
    if (request_.has_session()) {
      auto session_id = request_.get_cached_session_id();
      auto session = session_manager::get().find_session(session_id);
      if (session != nullptr && session->get_need_set_to_client()) {
        response_.add_cookie(session->get_session_cookie());
        session->set_need_set_to_client(false);
      }
    }
  }

 private:
  static constexpr size_t websocket_read_size = 4096;
  static constexpr size_t websocket_write_size = 64 * 1024;

  async_simple::coro::Lazy<std::error_code> read_websocket_buffer(size_t size) {
    while (head_buf_.size() < size) {
      if (auto ec = co_await flush_websocket(); ec) {
        co_return ec;
      }
#ifdef INJECT_FOR_HTTP_SEVER_TEST
      if (read_failed_forever_) {
        co_return std::make_error_code(std::errc::io_error);
      }
#endif
      set_last_time();
      auto buffer = head_buf_.prepare(std::min(
          websocket_read_size, head_buf_.max_size() - head_buf_.size()));
      std::pair<std::error_code, size_t> read;
#ifdef CINATRA_ENABLE_SSL
      if (use_ssl_) {
        read = co_await coro_io::async_read_some(*ssl_stream_, buffer);
      }
      else {
#endif
        read = co_await coro_io::async_read_some(socket_, buffer);
#ifdef CINATRA_ENABLE_SSL
      }
#endif
      head_buf_.commit(read.second);
      if (read.first) {
        co_return read.first;
      }
    }
    co_return std::error_code{};
  }

  bool match_buffered_header(detail::bounded_http_header_matcher matcher,
                             size_t &size) const {
    auto data = head_buf_.data();
    auto begin = asio::buffers_begin(data);
    auto [end, complete] = matcher(begin, asio::buffers_end(data));
    if (complete) {
      size = static_cast<size_t>(end - begin);
    }
    return complete;
  }

  bool plain_socket() const noexcept {
#ifdef CINATRA_ENABLE_SSL
    if (use_ssl_) {
      return false;
    }
#endif
    return true;
  }

  // Keep route matching temporaries out of the per-connection coroutine.
  using coro_handler_type = std::function<async_simple::coro::Lazy<void>(
      coro_http_request &, coro_http_response &)>;

  bool route_radix(coro_handler_type &async_handler) {
    const auto method = parser_.method();
    std::string path(method);
    path.append(" ").append(parser_.url());
    std::function<void(coro_http_request &, coro_http_response &)> handler;
    if (router_.get_router_tree()->get(path, method, request_.params_,
                                       handler)) {
      if (handler) {
        handler(request_, response_);
      }
      else {
        response_.set_status(status_type::not_found);
      }
      return true;
    }
    if (!router_.get_coro_router_tree()->get_coro(
            path, method, request_.params_, async_handler)) {
      return false;
    }
    if (!async_handler) {
      response_.set_status(status_type::not_found);
    }
    return true;
  }

  async_simple::coro::Lazy<void> route_fallback(std::string_view key) {
    bool matched = false;
    std::string path(key);
    auto coro_routes = router_.get_coro_regex_handlers();
    for (auto &entry : coro_routes) {
      if (std::regex_match(path, request_.matches_, std::get<0>(entry))) {
        if (auto handler = std::get<1>(entry)) {
          co_await handler(request_, response_);
          matched = true;
        }
      }
    }
    if (!matched) {
      auto routes = router_.get_regex_handlers();
      for (auto &entry : routes) {
        if (std::regex_match(path, request_.matches_, std::get<0>(entry))) {
          if (auto handler = std::get<1>(entry)) {
            handler(request_, response_);
            matched = true;
          }
        }
      }
    }
    if (!matched) {
      if (default_handler_) {
        co_await default_handler_(request_, response_);
      }
      else {
        response_.set_status(status_type::not_found);
      }
    }
  }

  void prepare_reply() {
    if (multi_buf_) {
      // chunk_size_str_ owns the compact header until the write completes.
      buffers_.reserve(16);
      response_.to_buffers_for_write(buffers_, chunk_size_str_);
    }
    else {
      if (resp_str_.capacity() < 128) {
        resp_str_.reserve(128);
      }
      response_.build_resp_str(resp_str_);
    }
  }

  // Only the socket executor enters this path. A worker can reuse capacity
  // after a full synchronous write. On every fallback the connection retains
  // its own string until the last byte has been sent.
  bool try_write_reply() {
    thread_local std::string scratch;
    if (resp_str_.empty() && scratch.capacity() > resp_str_.capacity()) {
      resp_str_.swap(scratch);
    }
    prepare_reply();
#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (write_failed_forever_) {
      return false;
    }
#endif
    if (resp_str_.size() > optimistic_write_limit) {
      return false;
    }
    set_last_time();
    std::error_code ec;
    auto n = write_now(asio::buffer(resp_str_), ec);
    if (ec) {
      CINATRA_LOG_ERROR << "async_write error: " << ec.message();
      close();
      return true;
    }
    if (n != resp_str_.size()) {
      resp_str_.erase(0, n);
      return false;
    }
    if (resp_str_.capacity() <= optimistic_write_limit) {
      resp_str_.clear();
      resp_str_.swap(scratch);
    }
    return true;
  }

  static constexpr size_t optimistic_write_limit = 4 * 1024;

  template <typename Buffers>
  size_t write_now(const Buffers &buffers, std::error_code &ec) {
    if (!socket_.non_blocking()) {
      socket_.non_blocking(true, ec);
      if (ec) {
        return 0;
      }
    }
    auto written = socket_.write_some(buffers, ec);
    if (ec == asio::error::would_block || ec == asio::error::try_again) {
      ec.clear();
    }
    return written;
  }

  // Own temporary buffer sequences while retaining references to lvalues.
  template <typename AsioBuffer>
  async_simple::coro::Lazy<std::pair<std::error_code, size_t>>
  async_write_optimistic(AsioBuffer buffer) {
    // Inspect the sequence when the Lazy starts, including response headers.
    auto size = asio::buffer_size(buffer);
    std::error_code ec;
    if (size == 0) {
      if (!socket_.is_open()) {
        ec = asio::error::bad_descriptor;
      }
      co_return std::pair{ec, size_t{0}};
    }
    if (size > optimistic_write_limit) {
      coro_io::callback_awaitor<std::pair<std::error_code, size_t>> awaitor;
      co_return co_await awaitor.await_resume([&](auto handler) {
        asio::async_write(socket_, buffer, [handler](auto ec, auto n) {
          handler.set_value_then_resume(ec, n);
        });
      });
    }
    auto written = write_now(buffer, ec);
    if (ec || written == size) {
      co_return std::pair{ec, written};
    }

    co_return co_await async_write_remaining(buffer, written);
  }

  // Keep buffer slicing and its allocation off the full-write fast path.
  template <typename AsioBuffer>
  async_simple::coro::Lazy<std::pair<std::error_code, size_t>>
  async_write_remaining(AsioBuffer &buffer, size_t written) {
    auto it = asio::buffer_sequence_begin(buffer);
    auto end = asio::buffer_sequence_end(buffer);
    std::vector<asio::const_buffer> remaining;
    remaining.reserve(std::distance(it, end));
    auto skip = written;
    for (; it != end; ++it) {
      asio::const_buffer part(*it);
      if (skip >= part.size()) {
        skip -= part.size();
        continue;
      }
      remaining.push_back(part + skip);
      skip = 0;
    }
    auto [write_ec, n] = co_await coro_io::async_write(socket_, remaining);
    co_return std::pair{write_ec, written + n};
  }

  async_simple::coro::Lazy<bool> write_chunked_owned(std::string chunked_data,
                                                     bool eof = false) {
    response_.set_delay(true);
    std::vector<asio::const_buffer> buffers;
    std::string chunk_size_str;
    to_chunked_buffers(buffers, chunk_size_str, chunked_data, eof);
    auto [ec, _] = co_await async_write(buffers);
    if (ec) {
      CINATRA_LOG_ERROR << "async_write error: " << ec.message();
      close();
      co_return false;
    }

    co_return true;
  }

  async_simple::coro::Lazy<bool> write_sse_payload() {
    response_.set_delay(true);
    buffers_.clear();
    to_chunked_buffers(buffers_, chunk_size_str_, sse_payload_, false);
    co_return co_await reply(false);
  }

  bool check_keep_alive() {
    if (parser_.has_close()) {
      return false;
    }
    return true;
  }

  void build_ws_handshake_head() {
    uint8_t sha1buf[20], key_src[60];
    char accept_key[29];

    std::memcpy(key_src, request_.get_header_value("sec-websocket-key").data(),
                24);
    std::memcpy(key_src + 24, ws_guid, 36);
    sha1_context ctx;
    init(ctx);
    update(ctx, key_src, sizeof(key_src));
    finish(ctx, sha1buf);

    code_utils::base64_encode(accept_key, sha1buf, sizeof(sha1buf), 0);

    response_.set_status_and_content(status_type::switching_protocols, "");

    response_.add_header("Upgrade", "WebSocket");
    response_.add_header("Connection", "Upgrade");
    response_.add_header("Sec-WebSocket-Accept", std::string(accept_key, 28));
    auto protocal_str = request_.get_header_value("sec-websocket-protocol");
#ifdef CINATRA_ENABLE_GZIP
    if (is_client_ws_compressed_) {
      response_.add_header("Sec-WebSocket-Extensions",
                           "permessage-deflate; client_no_context_takeover");
    }
#endif
    if (!protocal_str.empty()) {
      response_.add_header("Sec-WebSocket-Protocol", std::string(protocal_str));
    }
  }

  void set_address_impl(std::string &address, bool remote = true) {
    if (has_closed_) {
      return;
    }

    std::error_code ec;
    auto pt = remote ? socket_.remote_endpoint(ec) : socket_.local_endpoint(ec);
    if (ec) {
      return;
    }
    try {
      address = pt.address().to_string();
    } catch (...) {
      return;
    }
    address.append(":").append(std::to_string(pt.port()));
  }

 private:
  friend class multipart_reader_t<coro_http_connection>;

  async_simple::coro::Lazy<bool> reply_pipelined() {
    resp_str_.reserve(512);
    response_.build_resp_str(resp_str_);

    while (true) {
      size_t left_size = head_buf_.size();
      auto next_data_ptr = asio::buffer_cast<const char *>(head_buf_.data());
      std::string_view left_content{next_data_ptr, left_size};
      size_t pos = left_content.find(TWO_CRCF);
      if (pos == std::string_view::npos) {
        // Keep an incomplete next request for the next read.
        break;
      }
      if (pos + TWO_CRCF.length() > max_http_header_size_) {
        coro_http_response rejected(this);
        rejected.need_date_head(response_.need_date());
        rejected.need_server_head(response_.need_server());
        rejected.set_status_and_content(
            status_type::request_header_fields_too_large,
            "request header too large");
        rejected.build_resp_str(resp_str_);
        head_buf_.consume(head_buf_.size());
        keep_alive_ = false;
        break;
      }
      http_parser parser;
      int head_len = parser.parse_request(next_data_ptr, left_size, 0);
      if (head_len <= 0) {
        CINATRA_LOG_ERROR << "parse http header error";
        response_.set_status_and_content(status_type::bad_request,
                                         "invalid http protocol");
        co_await reply();
        close();
        break;
      }

      head_buf_.consume(pos + TWO_CRCF.length());

      std::string_view next_key = {
          parser.method().data(),
          parser.method().length() + 1 + parser.url().length()};

      coro_http_request req(parser, this);
      coro_http_response resp(this);
      resp.need_date_head(response_.need_date());
      resp.need_server_head(response_.need_server());
      if (auto handler = router_.get_handler(next_key); handler) {
        router_.route(handler, req, resp, next_key);
      }
      else {
        if (auto coro_handler = router_.get_coro_handler(next_key);
            coro_handler) {
          co_await router_.route_coro(coro_handler, req, resp, next_key);
        }
        else {
          resp.set_status(status_type::not_found);
        }
      }

      resp.build_resp_str(resp_str_);
    }

    auto [write_ec, _] = co_await async_write(asio::buffer(resp_str_));
    if (write_ec) {
      CINATRA_LOG_ERROR << "async_write error: " << write_ec.message();
      close();
      co_return false;
    }
    co_return true;
  }

  asio::streambuf &get_chunked_buffer() {
    if (!chunked_buf_) {
      chunked_buf_ = std::make_unique<asio::streambuf>();
    }
    return *chunked_buf_;
  }

  coro_io::ExecutorWrapper<> *executor_;
  asio::ip::tcp::socket socket_;
  coro_http_router &router_;
  size_t max_http_header_size_ = 8 * 1024;
  // The header matcher enforces the limit independently of read capacity.
  asio::streambuf head_buf_;
  std::string body_;
  std::unique_ptr<asio::streambuf> chunked_buf_;
  http_parser parser_;
  bool keep_alive_;
  coro_http_request request_;
  coro_http_response response_;
  std::vector<asio::const_buffer> buffers_;
  std::atomic<bool> has_closed_{false};
  uint64_t conn_id_{0};
  std::function<void(const uint64_t &conn_id)> quit_cb_ = nullptr;
  bool checkout_timeout_ = false;
  std::atomic<std::chrono::system_clock::time_point> last_rwtime_ =
      std::chrono::system_clock::now();
  uint64_t max_part_size_ = 8 * 1024 * 1024;
  std::string resp_str_;
  bool multipart_body_finished_ = false;

  struct websocket_state {
    websocket codec;
    std::string pending;
#ifdef CINATRA_ENABLE_GZIP
    std::string inflated;
#endif
  };

  websocket_state &ws_state() {
    if (!websocket_) {
      websocket_ = std::make_unique<websocket_state>();
    }
    return *websocket_;
  }

  std::unique_ptr<websocket_state> websocket_;
  bool ws_auto_flush_ = true;
#ifdef CINATRA_ENABLE_GZIP
  bool is_client_ws_compressed_ = false;
#endif
#ifdef CINATRA_ENABLE_SSL
  std::shared_ptr<asio::ssl::context> ssl_ctx_;
#ifdef CINATRA_OPENSSL_SOCKET_BIO
#ifdef CINATRA_PICOTLS_TLS
  using server_tls_stream = detail::picotls_socket_stream;
#else
  using server_tls_stream = detail::socket_tls_stream;
#endif
#else
  using server_tls_stream = asio::ssl::stream<asio::ip::tcp::socket &>;
#endif
  std::unique_ptr<server_tls_stream> ssl_stream_;
  bool use_ssl_ = false;
#endif
  bool need_shrink_every_time_ = false;
  bool multi_buf_ = true;
  std::function<async_simple::coro::Lazy<void>(coro_http_request &,
                                               coro_http_response &)>
      default_handler_ = nullptr;
  std::string chunk_size_str_;
  std::string sse_payload_;
  std::string remote_addr_;
  int64_t max_http_body_len_ = 0;
#ifdef INJECT_FOR_HTTP_SEVER_TEST
  bool write_failed_forever_ = false;
  bool read_failed_forever_ = false;
#endif
};
}  // namespace cinatra
