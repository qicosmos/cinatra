#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/socket.h>
#endif

#include "cinatra/coro_http_client.hpp"
#include "cinatra/coro_http_response.hpp"
#include "cinatra/coro_http_router.hpp"
#include "cinatra/define.h"
#include "cinatra/http_parser.hpp"
#include "cinatra/mime_types.hpp"
#include "cinatra_log_wrapper.hpp"
#include "coro_http_connection.hpp"
#include "ylt/coro_io/coro_file.hpp"
#include "ylt/coro_io/coro_io.hpp"
#include "ylt/coro_io/io_context_pool.hpp"
#include "ylt/coro_io/load_blancer.hpp"

namespace cinatra {
enum class file_resp_format_type {
  chunked,
  range,
};

// Change path only when an accepted regular sidecar exists. Prefer Brotli on
// equal weights. The empty result lets the caller serve the original file.
inline std::string_view select_precompressed_file(
    std::filesystem::path &path, std::string_view accept_encoding) {
  struct candidate {
    std::string_view encoding;
    const char *suffix;
    double quality;
  };
  std::array candidates{
      candidate{"br", ".br", accept_encoding_quality(accept_encoding, "br")},
      candidate{"gzip", ".gz",
                accept_encoding_quality(accept_encoding, "gzip")}};
  if (candidates[0].quality < candidates[1].quality) {
    std::swap(candidates[0], candidates[1]);
  }
  for (const auto &entry : candidates) {
    if (entry.quality <= 0) {
      break;
    }
    auto variant = path;
    variant += entry.suffix;
    std::error_code ec;
    if (std::filesystem::is_regular_file(
            std::filesystem::symlink_status(variant, ec))) {
      path = std::move(variant);
      return entry.encoding;
    }
  }
  return {};
}

class coro_http_server {
  using file_cache_type = std::unordered_map<std::string, std::string>;
  using file_cache_ptr = std::shared_ptr<file_cache_type>;

  // Completions may run after destruction on a caller-owned executor. Hold
  // mtx from the stopped check through the last access to the server so
  // stop() can safely leave cancelled callbacks on an external context.
  struct stop_state {
    std::mutex mtx;
    bool stopped = false;
  };

  struct connection_registry {
    std::mutex mtx;
    std::unordered_map<uint64_t, std::shared_ptr<coro_http_connection>>
        connections;
  };

  struct connection_resources {
    coro_http_router router;
    std::unique_ptr<coro_io::ExecutorWrapper<>> external_executor;
  };

 public:
  coro_http_server(asio::io_context &ctx, unsigned short port,
                   std::string address = "0.0.0.0")
      : out_ctx_(&ctx),
        port_(port),
        check_timer_(ctx),
        cache_refresh_timer_(ctx) {
    init_address(std::move(address));
  }

  coro_http_server(asio::io_context &ctx,
                   std::string address /* = "0.0.0.0:9001" */)
      : out_ctx_(&ctx), check_timer_(ctx), cache_refresh_timer_(ctx) {
    init_address(std::move(address));
  }

  coro_http_server(size_t thread_num, unsigned short port,
                   std::string address = "0.0.0.0", bool cpu_affinity = false)
      : pool_(std::make_unique<coro_io::io_context_pool>(thread_num,
                                                         cpu_affinity)),
        port_(port),
        check_timer_(pool_->get_executor()->get_asio_executor()),
        cache_refresh_timer_(pool_->get_executor()->get_asio_executor()) {
    init_address(std::move(address));
  }

  coro_http_server(size_t thread_num,
                   std::string address /* = "0.0.0.0:9001" */,
                   bool cpu_affinity = false)
      : pool_(std::make_unique<coro_io::io_context_pool>(thread_num,
                                                         cpu_affinity)),
        check_timer_(pool_->get_executor()->get_asio_executor()),
        cache_refresh_timer_(pool_->get_executor()->get_asio_executor()) {
    init_address(std::move(address));
  }

  ~coro_http_server() {
    CINATRA_LOG_INFO << "coro_http_server will quit";
    stop();
  }

  void set_no_delay(bool r) { no_delay_ = r; }

  // Configure automatic Date and Server headers before starting the server.
  void set_default_response_headers(bool enabled) {
    default_response_headers_ = enabled;
    server_header_ = enabled;
  }

  void set_server_header(bool enabled) { server_header_ = enabled; }

  void set_max_http_body_size(int64_t max_size) {
    max_http_body_len_ = max_size;
  }

  void set_max_http_header_size(size_t max_size) {
    max_http_header_size_ = max_size;
  }

#ifdef CINATRA_ENABLE_SSL
  void init_ssl(const std::string &cert_file, const std::string &key_file,
                const std::string &passwd = "") {
    cert_file_ = cert_file;
    key_file_ = key_file;
    passwd_ = passwd;
    use_ssl_ = true;
  }
#endif

  // only call once, not thread safe.
  std::error_code sync_start() noexcept {
    auto ret = async_start();
    ret.wait();
    return ret.value();
  }

  // only call once, not thread safe.
  async_simple::Future<std::error_code> async_start() {
    auto promise = std::make_shared<async_simple::Promise<std::error_code>>();
    auto future = promise->getFuture();
    // Publish all listeners before a concurrent request_stop() closes them.
    std::scoped_lock lock(stop_state_->mtx);
    if (stop_state_->stopped) {
      errc_ = asio::error::operation_aborted;
      promise->setValue(errc_);
      return future;
    }

    errc_ = listen();
    if (errc_) {
      promise->setValue(errc_);
    }
    else if (out_ctx_) {
      resources_->external_executor =
          std::make_unique<coro_io::ExecutorWrapper<>>(
              out_ctx_->get_executor());
      external_accept_done_ = std::move(promise);
      try {
        accept_external();
      } catch (...) {
        auto done = std::move(external_accept_done_);
        done->setValue(fail_external_accept());
      }
    }
    else {
      thd_ = std::thread([this] {
        pool_->run();
      });

      // Prearm several accepts on an owned, plaintext listener so a
      // readiness event can dispatch more than one new connection.
#ifdef CINATRA_ENABLE_SSL
      const bool prearm_accepts = !use_ssl_;
#else
      constexpr bool prearm_accepts = true;
#endif
      const size_t accept_depth = prearm_accepts ? 8 : 1;
      accept_pending_ = acceptors_.size() * accept_depth;
      auto on_accept_done = [promise, this](auto &&res) {
        if (res.hasError()) {
          accept_failed_ = true;
          CINATRA_LOG_ERROR << "accept coroutine failed";
          close_acceptors_async();
        }
        if (--accept_pending_ != 0) {
          return;
        }
        if (accept_failed_) {
          errc_ = std::make_error_code(std::errc::io_error);
        }
        // All successful accepts have registered their sockets. Closing
        // earlier could miss a connection and leave a pool worker running.
        close_connections();
        auto ec = errc_ ? errc_ : res.value();
        acceptor_close_waiter_.set_value();
        promise->setValue(ec);
      };
      for (size_t i = 0; i < acceptors_.size(); ++i) {
        auto *fixed_executor =
            acceptors_.size() > 1 || (prearm_accepts && pool_->pool_size() == 1)
                ? pool_->get_executor_at(i)
                : nullptr;
        for (size_t slot = 0; slot < accept_depth; ++slot) {
          accept(*acceptors_[i], fixed_executor, prearm_accepts)
              .start(on_accept_done);
        }
      }
    }
    return future;
  }

  // May be called repeatedly from any thread, including an HTTP handler.
  // Initiate shutdown without waiting for accept completions or joining
  // workers. The owner must still call stop() or destroy the server.
  void request_stop() {
    {
      std::scoped_lock lock(stop_state_->mtx);
      if (stop_state_->stopped) {
        return;
      }
      stop_state_->stopped = true;
      check_timer_.cancel();
      cache_refresh_timer_.cancel();
    }

    if (pool_) {
      // The last accept completion closes the connections.
      close_acceptors_async();
      return;
    }

    // The caller may be the only runner of the external context. Late
    // completions check stopped before accessing the server.
    for (auto &acceptor : acceptors_) {
      asio::error_code ec;
      acceptor->close(ec);
    }
    close_connections();
    if (auto done = std::move(external_accept_done_)) {
      // A continuation may destroy the server. Complete outside all locks
      // and do not access members afterwards.
      done->setValue(std::error_code{asio::error::operation_aborted});
    }
  }

  // Blocking cleanup by the owner. Sequential calls are idempotent.
  // Never join or destroy the server on one of its own pool workers.
  void stop() {
    if (!pool_) {
      request_stop();
      return;
    }

    for (size_t i = 0; i < pool_->pool_size(); ++i) {
      if (pool_->get_executor_at(i)
              ->get_asio_executor()
              .running_in_this_thread()) {
        assert(false && "Use request_stop() on a server pool worker");
        request_stop();
        return;
      }
    }

    request_stop();
    if (thd_.joinable()) {
      acceptor_close_waiter_.get_future().wait();
    }
    pool_->stop();
    if (thd_.joinable()) {
      thd_.join();
    }
  }

  // call it after server async_start or sync_start.
  uint16_t port() const { return port_; }

  template <http_method... method, typename Func, typename... Aspects>
  void set_http_handler(std::string key, Func handler, Aspects &&...asps) {
    static_assert(sizeof...(method) >= 1, "must set http_method");
    if constexpr (sizeof...(method) == 1) {
      (resources_->router.set_http_handler<method>(
           std::move(key), std::move(handler), std::forward<Aspects>(asps)...),
       ...);
    }
    else {
      (resources_->router.set_http_handler<method>(
           key, handler, std::forward<Aspects>(asps)...),
       ...);
    }
  }

  template <http_method... method, typename Func, typename... Aspects>
  void set_http_handler(std::string key, Func handler,
                        util::class_type_t<Func> &owner, Aspects &&...asps) {
    static_assert(std::is_member_function_pointer_v<Func>,
                  "must be member function");
    using return_type = typename util::function_traits<Func>::return_type;
    if constexpr (coro_io::is_lazy_v<return_type>) {
      std::function<async_simple::coro::Lazy<void>(coro_http_request & req,
                                                   coro_http_response & resp)>
          f = std::bind(handler, &owner, std::placeholders::_1,
                        std::placeholders::_2);
      set_http_handler<method...>(std::move(key), std::move(f),
                                  std::forward<Aspects>(asps)...);
    }
    else {
      std::function<void(coro_http_request & req, coro_http_response & resp)>
          f = std::bind(handler, &owner, std::placeholders::_1,
                        std::placeholders::_2);
      set_http_handler<method...>(std::move(key), std::move(f),
                                  std::forward<Aspects>(asps)...);
    }
  }

  template <http_method... method, typename... Aspects>
  void set_http_proxy_handler(std::string url_path,
                              std::vector<std::string_view> hosts,
                              coro_io::load_blance_algorithm type =
                                  coro_io::load_blance_algorithm::random,
                              std::vector<int> weights = {},
                              Aspects &&...aspects) {
    if (hosts.empty()) {
      throw std::invalid_argument("not config hosts yet!");
    }

    auto load_blancer =
        std::make_shared<coro_io::load_blancer<coro_http_client>>(
            coro_io::load_blancer<coro_http_client>::create(
                hosts, {.lba = type}, weights));
    auto handler =
        [this, load_blancer, type](
            coro_http_request &req,
            coro_http_response &response) -> async_simple::coro::Lazy<void> {
      co_await load_blancer->send_request(
          [this, &req, &response](
              coro_http_client &client,
              std::string_view host) -> async_simple::coro::Lazy<void> {
            co_await reply(client, host, req, response);
          });
    };

    if constexpr (sizeof...(method) == 0) {
      set_http_handler<http_method::GET, http_method::POST, http_method::DEL,
                       http_method::HEAD, http_method::PUT, http_method::PATCH,
                       http_method::CONNECT, http_method::TRACE,
                       http_method::OPTIONS>(url_path, std::move(handler),
                                             std::forward<Aspects>(aspects)...);
    }
    else {
      set_http_handler<method...>(url_path, std::move(handler),
                                  std::forward<Aspects>(aspects)...);
    }
  }

  template <http_method... method, typename... Aspects>
  void set_websocket_proxy_handler(std::string url_path,
                                   std::vector<std::string_view> hosts,
                                   coro_io::load_blance_algorithm type =
                                       coro_io::load_blance_algorithm::random,
                                   std::vector<int> weights = {},
                                   Aspects &&...aspects) {
    if (hosts.empty()) {
      throw std::invalid_argument("not config hosts yet!");
    }

    auto load_blancer =
        std::make_shared<coro_io::load_blancer<coro_http_client>>(
            coro_io::load_blancer<coro_http_client>::create(
                hosts, {.lba = type}, weights));

    set_http_handler<cinatra::GET>(
        url_path,
        [load_blancer](coro_http_request &req, coro_http_response &resp)
            -> async_simple::coro::Lazy<void> {
          websocket_result result{};
          while (true) {
            result = co_await req.get_conn()->read_websocket();
            if (result.ec) {
              break;
            }

            if (result.type == ws_frame_type::WS_CLOSE_FRAME) {
              CINATRA_LOG_INFO << "close frame";
              break;
            }

            auto ret = co_await load_blancer->send_request(
                [&req, result](coro_http_client &client, std::string_view host)
                    -> async_simple::coro::Lazy<std::error_code> {
                  auto r =
                      co_await client.write_websocket(std::string(result.data));
                  if (r.net_err) {
                    co_return r.net_err;
                  }
                  auto data = co_await client.read_websocket();
                  if (data.net_err) {
                    co_return data.net_err;
                  }
                  auto ec = co_await req.get_conn()->write_websocket(
                      std::string(result.data));
                  if (ec) {
                    co_return ec;
                  }
                  co_return std::error_code{};
                });
            if (!ret.has_value()) {
              req.get_conn()->close();
              break;
            }
          }
        },
        std::forward<Aspects>(aspects)...);
  }

  void set_max_size_of_cache_files(size_t max_size = 3 * 1024 * 1024) {
    store_file_cache(read_cache_files(static_dir_, max_size));
  }

  const coro_http_router &get_router() const { return resources_->router; }

  void set_file_resp_format_type(file_resp_format_type type) {
    format_type_ = type;
  }

  // Configure before starting the server. Range requests use the original file.
  void enable_precompressed_static_files(bool enabled = true) {
    precompressed_static_files_ = enabled;
  }

  void set_transfer_chunked_size(size_t size) { chunked_size_ = size; }

  // Enable background cache refresh for the static resource directory.
  // The timer checks the directory mtime every `interval`; only when the
  // directory has changed (file added/removed) is the cache rebuilt.
  void set_cache_refresh_interval(
      std::chrono::steady_clock::duration interval = std::chrono::seconds(3),
      size_t max_file_size = 3 * 1024 * 1024) {
    std::scoped_lock lock(stop_state_->mtx);
    if (stop_state_->stopped) {
      return;
    }
    cache_refresh_interval_ = interval;
    max_cache_file_size_ = max_file_size;
    start_cache_refresh();
  }

#ifdef INJECT_FOR_HTTP_SEVER_TEST
  void set_write_failed_forever(bool r) { write_failed_forever_ = r; }

  void set_read_failed_forever(bool r) { read_failed_forever_ = r; }

  enum class accept_failure_mode { none, first, all };

  void set_accept_exception(accept_failure_mode mode) {
    accept_failure_ = mode;
  }

  void defer_check_timer_completion() { defer_check_timer_ = true; }

  void set_cache_worker_for_test(asio::io_context &worker) {
    cache_worker_ = &worker;
  }

#endif

  template <typename... Aspects>
  void set_static_res_dir(std::string_view uri_suffix = "",
                          std::string file_path = "www", Aspects &&...aspects) {
    bool has_double_dot = (file_path.find("..") != std::string::npos) ||
                          (uri_suffix.find("..") != std::string::npos);
    if (std::filesystem::path(file_path).has_root_path() ||
        std::filesystem::path(uri_suffix).has_root_path() || has_double_dot) {
      CINATRA_LOG_ERROR << "invalid file path: " << file_path;
      std::exit(1);
    }

    if (!uri_suffix.empty()) {
      static_dir_router_path_ =
          std::filesystem::path(uri_suffix).make_preferred().string();
    }

    // Track whether a named subdirectory was given, which determines the URI
    // prefix when uri_suffix is also empty.
    bool has_named_dir = false;
    if (!file_path.empty()) {
      file_path = std::filesystem::path(file_path).filename().string();
      if (file_path.empty()) {
        static_dir_ = fs::absolute(fs::current_path().string()).string();
      }
      else {
        static_dir_ =
            std::filesystem::path(file_path).make_preferred().string();
        has_named_dir = true;
      }
    }
    else {
      static_dir_ = fs::absolute(fs::current_path().string()).string();
    }

    // URI prefix: use uri_suffix if given, otherwise serve at root "/(.+)"
    std::string uri_prefix;
    if (!static_dir_router_path_.empty()) {
      uri_prefix = "/" + static_dir_router_path_;
    }
    std::string pattern = uri_prefix + "/(.+)";
    set_http_handler<cinatra::GET>(
        pattern,
        [this, base_dir = static_dir_](
            coro_http_request &req,
            coro_http_response &resp) -> async_simple::coro::Lazy<void> {
          std::string rel = req.matches_.str(1);
          replace_all(rel, "\\", "/");
          std::string file_name;
          try {
            // Windows path conversion can throw before an error_code is used.
            file_name = (fs::path(base_dir) / rel).make_preferred().string();
          } catch (const std::system_error &) {
            resp.set_status(status_type::bad_request);
            co_return;
          }

          std::error_code path_ec;
          auto base = fs::weakly_canonical(base_dir, path_ec);
          if (path_ec) {
            resp.set_status(status_type::bad_request);
            co_return;
          }
          auto abs = fs::weakly_canonical(file_name, path_ec);
          auto relative = abs.lexically_relative(base);
          if (path_ec || relative.empty() || *relative.begin() == "..") {
            resp.set_status(status_type::bad_request);
            co_return;
          }

          co_await serve_static_file_(file_name, req, resp);
        },
        std::forward<Aspects>(aspects)...);

    set_cache_refresh_interval(std::chrono::seconds(3));
  }

 public:
  async_simple::coro::Lazy<void> serve_static_file_(
      const std::string &file_name, coro_http_request &req,
      coro_http_response &resp) {
    std::string_view extension = get_extension(file_name);
    std::string_view mime = get_mime_type(extension);
    auto range_str = req.get_header_value("Range");

    std::string selected_file;
    std::string_view encoding;
    if (precompressed_static_files_ && range_str.empty()) {
      const auto accept = req.get_accept_encoding();
      if (!accept.empty()) {
        fs::path variant(file_name);
        encoding = select_precompressed_file(variant, accept);
        if (!encoding.empty()) {
          selected_file = variant.string();
        }
      }
    }
    const auto &read_path = encoding.empty() ? file_name : selected_file;
    auto cache = load_file_cache();
    if (cache && (!precompressed_static_files_ || range_str.empty())) {
      if (auto it = cache->find(read_path); it != cache->end()) {
        auto range_header = build_range_header(
            mime, file_name, std::to_string(it->second.size()), 200, {},
            encoding);
        resp.set_delay(true);
        const std::string &body = it->second;
        std::array<asio::const_buffer, 2> arr{asio::buffer(range_header),
                                              asio::buffer(body)};
        co_await req.get_conn()->async_write(arr);
        co_return;
      }
    }

    std::string content;
    detail::resize(content, chunked_size_);

    if (fs::is_directory(read_path)) {
      resp.set_status(status_type::not_found);
      co_return;
    }

    std::error_code size_ec;
    size_t file_size = fs::file_size(read_path, size_ec);
    if (size_ec) {
      resp.set_status(status_type::not_found);
      co_return;
    }

    coro_io::coro_file in_file{};
    in_file.open(read_path, std::ios::in);
    if (!in_file.is_open()) {
#ifndef NDEBUG
      resp.set_status_and_content(status_type::not_found,
                                  file_name + " not found");
#else
      resp.set_status(status_type::not_found);
#endif
      co_return;
    }

    if (format_type_ == file_resp_format_type::chunked && range_str.empty()) {
      resp.add_header("Content-Type", std::string{mime});
      if (precompressed_static_files_) {
        resp.add_header("Vary", "Accept-Encoding");
        if (!encoding.empty()) {
          resp.add_header("Content-Encoding", std::string(encoding));
        }
      }
      resp.set_format_type(format_type::chunked);
      bool ok;
      if (ok = co_await resp.get_conn()->begin_chunked(); !ok) {
        co_return;
      }
      while (true) {
        auto [ec, size] =
            co_await in_file.async_read(content.data(), content.size());
        if (ec) {
          resp.set_status(status_type::no_content);
          co_await resp.get_conn()->reply();
          co_return;
        }
        bool r = co_await resp.get_conn()->write_chunked(
            std::string_view(content.data(), size));
        if (!r) {
          co_return;
        }
        if (in_file.eof()) {
          co_await resp.get_conn()->end_chunked();
          break;
        }
      }
      co_return;
    }

    auto pos = range_str.find('=');
    if (pos != std::string_view::npos) {
      range_str = range_str.substr(pos + 1);
      bool is_valid = true;
      auto ranges = parse_ranges(range_str, file_size, is_valid);
      if (!is_valid) {
        resp.set_status(status_type::range_not_satisfiable);
        co_return;
      }
      assert(!ranges.empty());

      if (ranges.size() == 1) {
        auto [start, end] = ranges[0];
        in_file.seek(start, std::ios::beg);
        size_t part_size = end + 1 - start;
        int status = (part_size == file_size) ? 200 : 206;
        std::string content_range = "Content-Range: bytes ";
        content_range.append(std::to_string(start))
            .append("-")
            .append(std::to_string(end))
            .append("/")
            .append(std::to_string(file_size))
            .append(CRCF);
        auto range_header = build_range_header(
            mime, file_name, std::to_string(part_size), status, content_range);
        resp.set_delay(true);
        bool r = co_await req.get_conn()->write_data(range_header);
        if (!r) {
          co_return;
        }
        co_await send_single_part(in_file, content, req, resp, part_size);
      }
      else {
        resp.set_delay(true);
        std::string file_size_str = std::to_string(file_size);
        size_t content_len = 0;
        std::vector<std::string> multi_heads =
            build_part_heads(ranges, mime, file_size_str, content_len);
        auto range_header = build_multiple_range_header(content_len);
        bool r = co_await req.get_conn()->write_data(range_header);
        if (!r) {
          co_return;
        }
        for (int i = 0; i < ranges.size(); i++) {
          r = co_await req.get_conn()->write_data(multi_heads[i]);
          if (!r) {
            co_return;
          }
          auto [start, end] = ranges[i];
          bool ok = in_file.seek(start, std::ios::beg);
          if (!ok) {
            resp.set_status_and_content(status_type::bad_request,
                                        "invalid range");
            co_await resp.get_conn()->reply();
            co_return;
          }
          size_t part_size = end + 1 - start;
          std::string_view more =
              (i == (int)ranges.size() - 1) ? MULTIPART_END : CRCF;
          r = co_await send_single_part(in_file, content, req, resp, part_size,
                                        more);
          if (!r) {
            co_return;
          }
        }
      }
      co_return;
    }

    auto range_header = build_range_header(
        mime, file_name, std::to_string(file_size), 200, {}, encoding);
    resp.set_delay(true);
    bool r = co_await req.get_conn()->write_data(range_header);
    if (!r) {
      co_return;
    }
    while (true) {
      auto [ec, size] =
          co_await in_file.async_read(content.data(), content.size());
      if (ec) {
        resp.set_status(status_type::no_content);
        co_await resp.get_conn()->reply();
        co_return;
      }
      r = co_await req.get_conn()->write_data(
          std::string_view(content.data(), size));
      if (!r) {
        co_return;
      }
      if (in_file.eof()) {
        break;
      }
    }
  }

  void set_check_duration(auto duration) { check_duration_ = duration; }

  void set_timeout_duration(
      std::chrono::steady_clock::duration timeout_duration) {
    std::scoped_lock lock(stop_state_->mtx);
    if (stop_state_->stopped) {
      return;
    }
    if (timeout_duration > std::chrono::steady_clock::duration::zero()) {
      need_check_ = true;
      timeout_duration_ = timeout_duration;
      start_check_timer();
    }
  }

  void set_shrink_to_fit(bool r) { need_shrink_every_time_ = r; }

  void set_default_handler(std::function<async_simple::coro::Lazy<void>(
                               coro_http_request &, coro_http_response &)>
                               handler) {
    default_handler_ = std::move(handler);
  }

  void set_error_handler(
      std::function<void(coro_http_request &, coro_http_response &,
                         std::string_view)>
          handler) {
    resources_->router.set_error_handler(std::move(handler));
  }

  size_t connection_count() {
    std::scoped_lock lock(registry_->mtx);
    return registry_->connections.size();
  }

  std::string_view address() { return address_; }
  std::error_code get_errc() { return errc_; }

 private:
  std::error_code listen() {
    CINATRA_LOG_INFO << "begin to listen " << port_;
#ifdef CINATRA_ENABLE_SSL
    if (use_ssl_) {
      // Fully configure the context before any accept loop or TLS operation.
      // Connections retain it until their SSL streams have been destroyed.
      ssl_ctx_ = coro_http_connection::make_ssl_context(cert_file_, key_file_,
                                                        passwd_);
    }
#endif
    using asio::ip::tcp;
    asio::error_code ec;

#if defined(__FreeBSD__) && defined(SO_REUSEPORT_LB)
    constexpr int reuse_port_option = SO_REUSEPORT_LB;
#elif defined(SO_REUSEPORT) && (defined(__linux__) || defined(__DragonFly__))
    constexpr int reuse_port_option = SO_REUSEPORT;
#else
    constexpr int reuse_port_option = 0;
#endif
    const bool multi_acceptor = reuse_port_option != 0 && out_ctx_ == nullptr &&
                                pool_ != nullptr && pool_->pool_size() > 1;
    const size_t acceptor_count = multi_acceptor ? pool_->pool_size() : 1;

    auto executor_at = [this](size_t i) {
      if (out_ctx_ != nullptr) {
        return out_ctx_->get_executor();
      }
      return pool_->get_executor_at(i)->get_asio_executor();
    };

    asio::ip::tcp::resolver resolver(executor_at(0));
    auto results = resolver.resolve(address_, std::to_string(port_), ec);

    if (ec || results.empty()) {
      CINATRA_LOG_ERROR << "bad address: " << address_
                        << " error: " << ec.message();
      if (ec) {
        return ec;
      }
      return std::make_error_code(std::errc::address_not_available);
    }

    auto endpoint = results.begin()->endpoint();

    auto listen_one = [=](tcp::acceptor &acceptor, const tcp::endpoint &ep,
                          bool use_reuse_port) -> std::error_code {
      asio::error_code ec;
      acceptor.open(ep.protocol(), ec);
      if (ec) {
        return ec;
      }
#ifdef __GNUC__
      acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
      if (ec) {
        return ec;
      }
#endif
      if (use_reuse_port) {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__)
        const int enabled = 1;
        if (::setsockopt(acceptor.native_handle(), SOL_SOCKET,
                         reuse_port_option, &enabled, sizeof(enabled)) != 0) {
          return {errno, asio::system_category()};
        }
#endif
      }
      acceptor.bind(ep, ec);
      if (ec) {
        return ec;
      }
#ifdef _MSC_VER
      acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
      if (ec) {
        return ec;
      }
#endif
      acceptor.listen(asio::socket_base::max_listen_connections, ec);
      return ec;
    };

    std::vector<std::shared_ptr<tcp::acceptor>> listeners;
    listeners.reserve(acceptor_count);
    for (size_t i = 0; i < acceptor_count; ++i) {
      auto acceptor = std::make_shared<tcp::acceptor>(executor_at(i));
      ec = listen_one(*acceptor, endpoint, multi_acceptor);
      if (ec) {
        CINATRA_LOG_ERROR << "listen port: " << endpoint.port()
                          << " error: " << ec.message();
        return ec;
      }
      if (i == 0) {
        endpoint = acceptor->local_endpoint(ec);
        if (ec) {
          CINATRA_LOG_ERROR << "get local endpoint port: " << port_
                            << " error: " << ec.message();
          return ec;
        }
      }
      listeners.push_back(std::move(acceptor));
    }
    port_ = endpoint.port();
    acceptors_ = std::move(listeners);

    CINATRA_LOG_INFO << "listen port " << port_ << " successfully";
    return {};
  }

  std::error_code fail_external_accept() {
    asio::error_code ignored;
    acceptors_.front()->close(ignored);
    errc_ = std::make_error_code(std::errc::io_error);
    return errc_;
  }

  // An external context may have only one runner, and stop() can be called
  // by that runner. A pending accept must not require a synchronous wait.
  void accept_external() {
#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (accept_failure_ != accept_failure_mode::none) {
      throw std::runtime_error("injected accept failure");
    }
#endif
    acceptors_.front()->async_accept(
        [this, state = stop_state_](std::error_code ec,
                                    asio::ip::tcp::socket socket) {
          std::unique_lock lock(state->mtx);
          if (state->stopped) {
            return;
          }
          try {
            if (!ec) {
              start_connection(resources_->external_executor.get(),
                               std::move(socket));
            }
            if (ec != asio::error::operation_aborted &&
                ec != asio::error::bad_descriptor) {
              accept_external();
              return;
            }
          } catch (...) {
            ec = fail_external_accept();
          }

          auto done = std::move(external_accept_done_);
          lock.unlock();
          done->setValue(ec);
        });
  }

  async_simple::coro::Lazy<std::error_code> accept(
      asio::ip::tcp::acceptor &acceptor,
      coro_io::ExecutorWrapper<> *fixed_executor, bool prearmed) {
    // Initiate the queued accepts and close on the listener's executor.
    if (prearmed || acceptors_.size() > 1) {
      co_await coro_io::post(
          [] {
          },
          acceptor.get_executor());
    }
    for (;;) {
      auto *executor = fixed_executor ? fixed_executor : pool_->get_executor();
      asio::ip::tcp::socket socket(executor->get_asio_executor());
#ifdef INJECT_FOR_HTTP_SEVER_TEST
      if (accept_failure_ == accept_failure_mode::all ||
          (accept_failure_ == accept_failure_mode::first &&
           &acceptor == acceptors_.front().get())) {
        throw std::runtime_error("injected accept failure");
      }
#endif
      auto error = co_await coro_io::async_accept(acceptor, socket);
      if (error) {
        CINATRA_LOG_INFO << "accept failed, error: " << error.message();
        if (error == asio::error::operation_aborted ||
            error == asio::error::bad_descriptor) {
          co_return error;
        }
        continue;
      }

      start_connection(executor, std::move(socket));
    }
  }

  void start_connection(coro_io::ExecutorWrapper<> *executor,
                        asio::ip::tcp::socket &&socket) {
    uint64_t conn_id = conn_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    CINATRA_LOG_DEBUG << "new connection comming, id: " << conn_id;
    auto conn = std::make_shared<coro_http_connection>(
        executor, std::move(socket), resources_->router,
        default_response_headers_);
    if (server_header_ != default_response_headers_) {
      conn->set_server_header(server_header_);
    }
    if (no_delay_) {
      conn->tcp_socket().set_option(asio::ip::tcp::no_delay(true));
    }
    conn->set_max_http_body_size(max_http_body_len_);
    conn->set_max_http_header_size(max_http_header_size_);
    if (need_shrink_every_time_) {
      conn->set_shrink_to_fit(true);
    }
    if (need_check_) {
      conn->set_check_timeout(true);
    }
    if (default_handler_) {
      conn->set_default_handler(default_handler_);
    }

#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (write_failed_forever_) {
      conn->set_write_failed_forever(write_failed_forever_);
    }
    if (read_failed_forever_) {
      conn->set_read_failed_forever(read_failed_forever_);
    }
#endif

#ifdef CINATRA_ENABLE_SSL
    if (use_ssl_) {
      conn->init_ssl(ssl_ctx_);
    }
#endif

    // A queued close can outlive the server on an external io_context.
    // The registry owns the connection, so keep the back reference weak.
    conn->set_quit_callback(
        [weak = std::weak_ptr(registry_)](const uint64_t &id) {
          if (auto registry = weak.lock()) {
            std::scoped_lock lock(registry->mtx);
            registry->connections.erase(id);
          }
        },
        conn_id);

    {
      std::scoped_lock lock(registry_->mtx);
      registry_->connections.emplace(conn_id, conn);
    }

    start_one(conn, out_ctx_ ? resources_ : nullptr).via(executor).detach();
  }

  // External handlers can finish after the server. Retain their router and
  // executor until the connection coroutine has returned.
  static async_simple::coro::Lazy<void> start_one(
      std::shared_ptr<coro_http_connection> conn,
      [[maybe_unused]] std::shared_ptr<connection_resources>
          keep_alive) noexcept {
    auto work = asio::make_work_guard(conn->tcp_socket().get_executor());
    co_await conn->start();
  }

  void close_acceptors_async() {
    for (auto &acceptor : acceptors_) {
      // Keep the listener alive until the queued close runs.
      asio::dispatch(acceptor->get_executor(), [acceptor]() {
        asio::error_code ec;
        acceptor->cancel(ec);
        acceptor->close(ec);
      });
    }
  }

  void close_connections() {
    decltype(registry_->connections) connections;
    {
      std::scoped_lock lock(registry_->mtx);
      connections.swap(registry_->connections);
    }
    for (auto &entry : connections) {
      entry.second->close(false);
    }
  }

  static file_cache_ptr read_cache_files(const std::string &dir,
                                         size_t max_size) {
    std::error_code ec;
    auto new_cache = std::make_shared<file_cache_type>();
    for (const auto &file :
         std::filesystem::recursive_directory_iterator(dir, ec)) {
      if (ec) {
        continue;
      }

      if (!file.is_directory()) {
        size_t filesize = fs::file_size(file, ec);
        if (ec || filesize > max_size) {
          continue;
        }

        std::ifstream ifs(file.path(), std::ios::binary);
        if (ifs.is_open()) {
          std::string content;
          detail::resize(content, filesize);
          ifs.read(content.data(), content.size());
          new_cache->emplace(file.path().string(), std::move(content));
        }
      }
    }
    return new_cache;
  }

  // Called with stop_state_->mtx held. Reconfiguration invalidates both
  // a queued timer completion and an outstanding directory scan.
  void start_cache_refresh() {
    cache_refresh_timer_.expires_after(cache_refresh_interval_);
    cache_refresh_timer_.async_wait(
        [this, state = stop_state_,
         generation = ++cache_refresh_generation_](std::error_code ec) {
          if (ec) {
            return;
          }
          std::scoped_lock lock(state->mtx);
          if (state->stopped || generation != cache_refresh_generation_) {
            return;
          }

          scan_cache_directory(generation);
        });
  }

  // A slow scan must not block stop() or retain the server. Only publish
  // its result and rearm while the same timer is still active.
  void scan_cache_directory(uint64_t generation) {
    auto scan = [this, state = stop_state_, generation, dir = static_dir_,
                 previous = last_dir_mtime_, max_size = max_cache_file_size_] {
      std::error_code ec;
      auto mtime = fs::last_write_time(dir, ec);
      file_cache_ptr cache;
      if (!ec && mtime != previous) {
        try {
          cache = read_cache_files(dir, max_size);
        } catch (const std::exception &e) {
          CINATRA_LOG_WARNING << "cache refresh failed: " << e.what();
        }
      }
      std::scoped_lock lock(state->mtx);
      if (state->stopped || generation != cache_refresh_generation_) {
        return;
      }
      if (cache) {
        last_dir_mtime_ = mtime;
        store_file_cache(std::move(cache));
      }
      start_cache_refresh();
    };
#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (cache_worker_) {
      asio::post(*cache_worker_, std::move(scan));
      return;
    }
#endif
    asio::post(coro_io::get_global_block_executor()->get_asio_executor(),
               std::move(scan));
  }

  void start_check_timer() {
    check_timer_.expires_after(check_duration_);
    auto handler = [this, state = stop_state_](std::error_code ec) {
      if (ec) {
        return;
      }

      std::scoped_lock lock(state->mtx);
      if (state->stopped) {
        return;
      }

      check_timeout();
      start_check_timer();
    };
#ifdef INJECT_FOR_HTTP_SEVER_TEST
    if (defer_check_timer_) {
      check_timer_.async_wait(
          [ex = check_timer_.get_executor(), handler](std::error_code ec) {
            asio::post(ex, [handler, ec] {
              handler(ec);
            });
          });
      return;
    }
#endif
    check_timer_.async_wait(std::move(handler));
  }

  void check_timeout() {
    auto cur_time = std::chrono::system_clock::now();
    std::vector<std::shared_ptr<coro_http_connection>> expired;
    {
      std::scoped_lock lock(registry_->mtx);
      auto &connections = registry_->connections;
      for (auto it = connections.begin(); it != connections.end();) {
        if (cur_time - it->second->get_last_rwtime() > timeout_duration_) {
          expired.push_back(std::move(it->second));
          it = connections.erase(it);
        }
        else {
          ++it;
        }
      }
    }
    for (auto &conn : expired) {
      conn->close(false);
    }
  }

  std::string build_multiple_range_header(size_t content_len) {
    std::string header_str = "HTTP/1.1 206 Partial Content\r\n";
    header_str.append("Content-Length: ");
    header_str.append(std::to_string(content_len)).append(CRCF);
    header_str.append("Content-Type: multipart/byteranges; boundary=");
    header_str.append(BOUNDARY).append(CRCF);
    append_static_encoding_headers(header_str);
    header_str.append(CRCF);
    return header_str;
  }

  std::vector<std::string> build_part_heads(auto &ranges, std::string_view mime,
                                            std::string_view file_size_str,
                                            size_t &content_len) {
    std::vector<std::string> multi_heads;
    for (auto [start, end] : ranges) {
      std::string part_header = "--";
      part_header.append(BOUNDARY).append(CRCF);
      part_header.append("Content-Type: ").append(mime).append(CRCF);
      part_header.append("Content-Range: ").append("bytes ");
      part_header.append(std::to_string(start))
          .append("-")
          .append(std::to_string(end))
          .append("/")
          .append(file_size_str)
          .append(TWO_CRCF);
      content_len += part_header.size();
      multi_heads.push_back(std::move(part_header));
      size_t part_size = end + 1 - start + CRCF.size();
      content_len += part_size;
    }
    content_len += (BOUNDARY.size() + 4);
    return multi_heads;
  }

  std::string build_range_header(std::string_view mime,
                                 std::string_view filename,
                                 std::string_view file_size_str,
                                 int status = 200,
                                 std::string_view content_range = "",
                                 std::string_view encoding = "") {
    std::string header_str = "HTTP/1.1 ";
    header_str.append(std::to_string(status));
    header_str.append(" OK\r\nAccept-Ranges: bytes\r\n");
    if (!content_range.empty()) {
      header_str.append(content_range);
    }
    if (mime.starts_with("text/") || mime.starts_with("image/") ||
        mime == "application/javascript" ||
        mime == "application/x-javascript" || mime == "application/json") {
      header_str.append("Content-Disposition: inline\r\n");
    }
    else {
      header_str.append("Content-Disposition: attachment;filename=");
      header_str.append(std::filesystem::path(filename).filename().string())
          .append("\r\n");
    }
    header_str.append("Connection: keep-alive\r\n");
    header_str.append("Content-Type: ").append(mime).append("\r\n");
    header_str.append("Content-Length: ");
    header_str.append(file_size_str).append(CRCF);
    append_static_encoding_headers(header_str, encoding);
    header_str.append(CRCF);
    return header_str;
  }

  void append_static_encoding_headers(std::string &header,
                                      std::string_view encoding = {}) const {
    if (precompressed_static_files_) {
      header.append("Vary: Accept-Encoding\r\n");
      if (!encoding.empty()) {
        header.append("Content-Encoding: ").append(encoding).append(CRCF);
      }
    }
  }

  async_simple::coro::Lazy<bool> send_single_part(auto &in_file, auto &content,
                                                  auto &req, auto &resp,
                                                  size_t part_size,
                                                  std::string_view more = "") {
    while (true) {
      size_t read_size = (std::min)(part_size, chunked_size_);
      if (read_size == 0) {
        break;
      }
      auto [ec, size] = co_await in_file.async_read(content.data(), read_size);
      if (ec) {
        resp.set_status(status_type::no_content);
        co_await resp.get_conn()->reply();
        co_return false;
      }

      part_size -= read_size;

      bool r = true;
      if (more.empty()) {
        r = co_await req.get_conn()->write_data(
            std::string_view(content.data(), size));
      }
      else {
        std::array<asio::const_buffer, 2> arr{
            asio::buffer(content.data(), size), asio::buffer(more)};
        auto [ec, _] = co_await req.get_conn()->async_write(arr);
        if (ec) {
          r = false;
        }
      }

      if (!r) {
        co_return false;
      }
    }

    co_return true;
  }

  template <class T, class Pred>
  size_t erase_if(std::span<T> &sp, Pred p) {
    auto it = std::remove_if(sp.begin(), sp.end(), p);
    size_t count = sp.end() - it;
    sp = std::span<T>(sp.data(), sp.data() + count);
    return count;
  }

  int remove_result_headers(resp_data &result, std::string_view value) {
    bool r = false;
    return erase_if(result.resp_headers, [&](http_header &header) {
      if (r) {
        return false;
      }

      r = (header.value.find(value) != std::string_view::npos);

      return r;
    });
  }

  void handle_response_header(resp_data &result, std::string &length) {
    int r = remove_result_headers(result, "chunked");
    if (r == 0) {
      r = remove_result_headers(result, "multipart/form-data");
      if (r) {
        length = std::to_string(result.resp_body.size());
        for (auto &[key, val] : result.resp_headers) {
          if (key == "Content-Length") {
            val = length;
            break;
          }
        }
      }
    }
  }

  async_simple::coro::Lazy<void> reply(coro_http_client &client,
                                       std::string_view host,
                                       coro_http_request &req,
                                       coro_http_response &response) {
    uri_t uri;
    std::string proxy_host;

    if (host.find("//") == std::string_view::npos) {
      proxy_host.append("http://").append(host);
      uri.parse_from(proxy_host.data());
    }
    else {
      uri.parse_from(host.data());
    }
    std::unordered_map<std::string, std::string> req_headers{
        {"Host", std::string(uri.host)}};
    std::string forwarded_headers;
    for (auto &[name, value] : req.get_headers()) {
      if (iequal0(name, "Host")) {
        continue;
      }
      if (iequal0(name, "Content-Length")) {
        req_headers["Content-Length"].assign(value);
        continue;
      }
      if (iequal0(name, "Connection")) {
        req_headers["Connection"].assign(value);
        continue;
      }
      forwarded_headers.append(name).append(": ").append(value).append(CRCF);
    }

    auto ctx = req_context<std::string_view>{
        .req_header = std::move(forwarded_headers), .content = req.get_body()};
    auto result = co_await client.async_request(
        req.full_url(), method_type(req.get_method()), std::move(ctx),
        std::move(req_headers));

    std::string length;
    handle_response_header(result, length);
    response.add_header_span(result.resp_headers);

    response.set_status_and_content_view(
        static_cast<status_type>(result.status), result.resp_body);
    co_await response.get_conn()->reply();
    response.set_delay(true);
  }

  void init_address(std::string address) {
#if __has_include(<ylt/easylog.hpp>)
    easylog::logger<>::instance();  // init easylog singleton to make sure
                                    // server destruct before easylog.
#endif

    if (size_t pos = address.find(':'); pos != std::string::npos) {
      auto port_sv = std::string_view(address).substr(pos + 1);

      uint16_t port;
      auto [ptr, ec] = std::from_chars(
          port_sv.data(), port_sv.data() + port_sv.size(), port, 10);
      if (ec != std::errc{}) {
        address_ = std::move(address);
        return;
      }

      port_ = port;
      address = address.substr(0, pos);
    }

    address_ = std::move(address);
  }

 private:
  void store_file_cache(file_cache_ptr cache) {
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    file_cache_.store(std::move(cache));
#else
    std::atomic_store(&file_cache_, std::move(cache));
#endif
  }

  file_cache_ptr load_file_cache() const {
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return file_cache_.load();
#else
    return std::atomic_load(&file_cache_);
#endif
  }

  std::unique_ptr<coro_io::io_context_pool> pool_;
  asio::io_context *out_ctx_ = nullptr;
  std::shared_ptr<async_simple::Promise<std::error_code>> external_accept_done_;
  uint16_t port_;
  std::string address_;
  std::error_code errc_ = {};
  std::vector<std::shared_ptr<asio::ip::tcp::acceptor>> acceptors_;
  std::thread thd_;
  std::promise<void> acceptor_close_waiter_;
  std::atomic<size_t> accept_pending_{0};
  std::atomic<bool> accept_failed_{false};
  bool no_delay_ = true;
  bool default_response_headers_ = true;
  bool server_header_ = true;

  std::atomic<uint64_t> conn_id_{0};
  std::shared_ptr<connection_registry> registry_ =
      std::make_shared<connection_registry>();
  std::chrono::steady_clock::duration check_duration_ =
      std::chrono::seconds(15);
  std::chrono::steady_clock::duration timeout_duration_{};
  asio::steady_timer check_timer_;
  bool need_check_ = false;
  std::shared_ptr<stop_state> stop_state_ = std::make_shared<stop_state>();

  std::string static_dir_router_path_ = "";
  std::string static_dir_ = "";
  size_t chunked_size_ = 1024 * 10;

#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
  std::atomic<file_cache_ptr> file_cache_;
#else
  file_cache_ptr file_cache_;
#endif
  asio::steady_timer cache_refresh_timer_;
  std::chrono::steady_clock::duration cache_refresh_interval_ =
      std::chrono::seconds(5);
  size_t max_cache_file_size_ = 3 * 1024 * 1024;
  fs::file_time_type last_dir_mtime_{};
  uint64_t cache_refresh_generation_ = 0;
  file_resp_format_type format_type_ = file_resp_format_type::range;
  bool precompressed_static_files_ = false;
#ifdef CINATRA_ENABLE_SSL
  std::shared_ptr<asio::ssl::context> ssl_ctx_;
  std::string cert_file_;
  std::string key_file_;
  std::string passwd_;
  bool use_ssl_ = false;
#endif
  std::shared_ptr<connection_resources> resources_ =
      std::make_shared<connection_resources>();
  bool need_shrink_every_time_ = false;
  std::function<async_simple::coro::Lazy<void>(coro_http_request &,
                                               coro_http_response &)>
      default_handler_ = nullptr;
  int64_t max_http_body_len_ = MAX_HTTP_BODY_SIZE;
  size_t max_http_header_size_ = 8 * 1024;
#ifdef INJECT_FOR_HTTP_SEVER_TEST
  bool write_failed_forever_ = false;
  bool read_failed_forever_ = false;
  accept_failure_mode accept_failure_ = accept_failure_mode::none;
  bool defer_check_timer_ = false;
  asio::io_context *cache_worker_ = nullptr;
#endif
};

using http_server = coro_http_server;
using request = coro_http_request;
using response = coro_http_response;
}  // namespace cinatra
