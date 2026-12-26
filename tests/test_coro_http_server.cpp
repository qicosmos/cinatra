#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#include "async_simple/coro/Lazy.h"
#include "async_simple/coro/SyncAwait.h"
#include "cinatra/coro_http_client.hpp"
#include "cinatra/coro_http_connection.hpp"
#include "cinatra/coro_http_server.hpp"
#include "cinatra/define.h"
#include "cinatra/response_cv.hpp"
#include "cinatra/utils.hpp"
#include "cinatra/ylt/coro_io/coro_io.hpp"
#include "cinatra/ylt/coro_io/io_context_pool.hpp"
#include "doctest/doctest.h"

using namespace cinatra;

using namespace std::chrono_literals;

namespace {
struct connection_write_test {
  asio::io_context context;
  coro_io::ExecutorWrapper<> executor{context.get_executor()};
  coro_http_router router;
  asio::ip::tcp::socket peer{context};
  std::shared_ptr<coro_http_connection> connection;
  std::string prefix;

  explicit connection_write_test(bool backpressure = false) {
    using asio::ip::tcp;
    tcp::acceptor listener(context, {asio::ip::address_v4::loopback(), 0});
    peer.open(tcp::v4());
    if (backpressure) {
      peer.set_option(tcp::socket::receive_buffer_size(1024));
    }
    peer.connect(listener.local_endpoint());
    connection = std::make_shared<coro_http_connection>(
        &executor, listener.accept(), router);
    if (backpressure) {
      auto &socket = connection->tcp_socket();
      socket.set_option(tcp::socket::send_buffer_size(1024));
      socket.non_blocking(true);
      std::string padding(4096, 'p');
      std::error_code ec;
      while (prefix.size() < 1024 * 1024) {
        auto n = socket.write_some(asio::buffer(padding), ec);
        prefix.append(padding.data(), n);
        if (ec) {
          break;
        }
      }
      CHECK((ec == asio::error::would_block || ec == asio::error::try_again));
    }
  }

  ~connection_write_test() {
    connection->close();
    std::error_code ec;
    peer.close(ec);
    context.restart();
    context.poll();
  }

  template <typename Factory>
  void check(Factory make_write, const std::string &payload,
             bool completes_inline) {
    using result_type = std::pair<std::error_code, size_t>;
    result_type result{std::make_error_code(std::errc::io_error), 0};
    bool done = false;
    auto non_blocking = connection->tcp_socket().non_blocking();
    auto operation = make_write(*connection);
    CHECK(connection->tcp_socket().non_blocking() == non_blocking);
    std::move(operation).start([&](auto &&value) {
      CHECK_FALSE(value.hasError());
      if (!value.hasError()) {
        result = value.value();
      }
      done = true;
    });
    CHECK(done == completes_inline);
    CHECK(connection->tcp_socket().non_blocking() ==
          (non_blocking || (!payload.empty() && payload.size() <= 4096)));

    const auto expected = prefix + payload;
    std::string received(expected.size(), '\0');
    std::error_code read_ec;
    size_t read_size = 0;
    asio::steady_timer deadline(context);
    deadline.expires_after(10s);
    deadline.async_wait([&](std::error_code ec) {
      if (!ec) {
        connection->close();
        peer.close(ec);
      }
    });
    asio::async_read(peer, asio::buffer(received),
                     [&](std::error_code ec, size_t n) {
                       read_ec = ec;
                       read_size = n;
                       deadline.cancel();
                     });
    context.run();
    CHECK(done);
    CHECK_FALSE(result.first);
    CHECK(result.second == payload.size());
    CHECK_FALSE(read_ec);
    CHECK(read_size == expected.size());
    CHECK(received == expected);
  }
};

std::vector<asio::const_buffer> split_write_buffers(std::string_view data) {
  std::vector<asio::const_buffer> buffers{asio::const_buffer{}};
  for (size_t offset = 0; offset < data.size(); offset += 32) {
    auto part = data.substr(offset, 32);
    buffers.push_back(asio::buffer(part.data(), part.size()));
  }
  buffers.emplace_back();
  return buffers;
}
}  // namespace

TEST_CASE("optimistic write handles buffer sequences") {
  connection_write_test test;
  std::string payload(4096, '\0');
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>('!' + i % 91);
  }

  SUBCASE("temporary single buffer") {
    test.check(
        [&](coro_http_connection &conn) {
          return conn.async_write(asio::buffer(payload));
        },
        payload, true);
  }
  SUBCASE("array of buffers") {
    std::array<asio::const_buffer, 2> buffers{
        asio::buffer(payload.data(), 123),
        asio::buffer(payload.data() + 123, payload.size() - 123)};
    test.check(
        [&](coro_http_connection &conn) {
          return conn.async_write(buffers);
        },
        payload, true);
  }
  SUBCASE("temporary sequence requires partial-write continuation") {
    // More buffers than one native write accepts forces a short write.
    test.check(
        [&](coro_http_connection &conn) {
          return conn.async_write(split_write_buffers(payload));
        },
        payload, false);
  }
}

TEST_CASE("optimistic write uses total size and 4KiB limit") {
  for (size_t size : {0, 4095, 4096, 4097}) {
    connection_write_test test;
    std::string payload(size, 'x');
    std::array<asio::const_buffer, 2> buffers{
        asio::buffer(payload.data(), size / 2),
        asio::buffer(payload.data() + size / 2, size - size / 2)};
    test.check(
        [&](coro_http_connection &conn) {
          return conn.async_write(buffers);
        },
        payload, size <= 4096);
  }
}

TEST_CASE("optimistic write drains socket backpressure") {
  connection_write_test test(true);
  std::string payload(4096, 'w');
  test.check(
      [&](coro_http_connection &conn) {
        return conn.async_write(split_write_buffers(payload));
      },
      payload, false);
}

TEST_CASE("optimistic write returns socket errors") {
  connection_write_test test;
  test.connection->tcp_socket().close();
  std::string payload = "closed socket";
  SUBCASE("empty buffer") { payload.clear(); }
  SUBCASE("nonempty buffer") {}
  bool done = false;
  test.connection->async_write(asio::buffer(payload)).start([&](auto &&value) {
    CHECK_FALSE(value.hasError());
    if (!value.hasError()) {
      CHECK(value.value().first == asio::error::bad_descriptor);
      CHECK(value.value().second == 0);
    }
    done = true;
  });
  test.context.run();
  CHECK(done);
}

TEST_CASE("optimistic write reports peer reset") {
  connection_write_test test;
  test.peer.set_option(asio::socket_base::linger(true, 0));
  test.peer.close();

  // Wait for the reset through the socket itself instead of a timing delay.
  char byte;
  std::error_code ec;
  test.connection->tcp_socket().read_some(asio::buffer(&byte, 1), ec);
  REQUIRE(ec);

  bool done = false;
  std::string payload = "peer reset";
  test.connection->async_write(asio::buffer(payload)).start([&](auto &&value) {
    CHECK_FALSE(value.hasError());
    if (!value.hasError()) {
      CHECK(value.value().first);
      CHECK(value.value().second == 0);
    }
    done = true;
  });
  test.context.run();
  CHECK(done);
}

TEST_CASE("optimistic HTTP preserves keep-alive across response sizes") {
  connection_write_test test;
  const std::array<size_t, 4> sizes{13, 3072, 8192, 13};
  bool multi_buf = true;
  SUBCASE("buffer sequence responses") {}
  SUBCASE("single buffer responses") { multi_buf = false; }
  size_t requests = 0;
  test.router.set_http_handler<GET>(
      "/", [&](coro_http_request &req, coro_http_response &resp) {
        req.get_conn()->set_multi_buf(multi_buf);
        resp.set_status_and_content(
            status_type::ok,
            std::string(sizes[requests], static_cast<char>('a' + requests)));
        ++requests;
      });

  bool server_done = false;
  test.connection->start().start([&](auto &&value) {
    CHECK_FALSE(value.hasError());
    server_done = true;
  });
  asio::steady_timer deadline(test.context);
  deadline.expires_after(10s);
  deadline.async_wait([&](std::error_code ec) {
    if (!ec) {
      test.connection->close();
      test.peer.close(ec);
    }
  });
  auto client = [&]() -> async_simple::coro::Lazy<void> {
    asio::streambuf received;
    for (size_t i = 0; i < sizes.size(); ++i) {
      std::string_view request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
      // Split a later request to exercise a header spanning multiple reads.
      if (i == 1) {
        auto [ec, _] = co_await coro_io::async_write(
            test.peer, asio::buffer(request.data(), 12));
        CHECK_FALSE(ec);
        request.remove_prefix(12);
      }
      auto [write_ec, _] = co_await coro_io::async_write(
          test.peer, asio::buffer(request.data(), request.size()));
      CHECK_FALSE(write_ec);
      auto [read_ec, header_size] =
          co_await coro_io::async_read_until(test.peer, received, TWO_CRCF);
      CHECK_FALSE(read_ec);
      if (read_ec) {
        co_return;
      }
      std::string_view header(asio::buffer_cast<const char *>(received.data()),
                              header_size);
      CHECK(header.starts_with("HTTP/1.1 200"));
      CHECK(header.find("Content-Length: " + std::to_string(sizes[i])) !=
            std::string_view::npos);
      received.consume(header_size);
      if (received.size() < sizes[i]) {
        auto [ec, _] = co_await coro_io::async_read(test.peer, received,
                                                    sizes[i] - received.size());
        CHECK_FALSE(ec);
      }
      std::string_view body(asio::buffer_cast<const char *>(received.data()),
                            received.size());
      CHECK(body == std::string(sizes[i], static_cast<char>('a' + i)));
      received.consume(sizes[i]);
    }
    std::error_code ec;
    test.peer.shutdown(asio::socket_base::shutdown_both, ec);
    test.peer.close(ec);
  };
  bool client_done = false;
  client().start([&](auto &&value) {
    CHECK_FALSE(value.hasError());
    client_done = true;
    deadline.cancel();
  });
  test.context.run();
  CHECK(client_done);
  CHECK(server_done);
  CHECK(requests == sizes.size());
}

TEST_CASE("request field limits reject before routing") {
  auto make_fields = [](size_t count) {
    std::string fields;
    fields.reserve(count * 2);
    for (size_t i = 0; i < count; ++i) {
      if (!fields.empty()) {
        fields.push_back('&');
      }
      fields.push_back('a');
    }
    return fields;
  };

  std::atomic<size_t> handler_calls = 0;
  coro_http_server server(1, 0);
  server.set_http_handler<GET, POST>(
      "/field-limit",
      [&handler_calls](coro_http_request &, coro_http_response &response) {
        ++handler_calls;
        response.set_status_and_content(status_type::ok, "accepted");
      });
  server.async_start();
  std::this_thread::sleep_for(50ms);

  const auto uri =
      "http://127.0.0.1:" + std::to_string(server.port()) + "/field-limit";
  const auto at_limit = make_fields(CINATRA_MAX_QUERY_FIELD_COUNT);
  const auto over_limit = make_fields(CINATRA_MAX_QUERY_FIELD_COUNT + 1);

  auto get_status = [](const std::string &target) {
    coro_http_client client;
    return client.get(target).status;
  };
  auto post_status = [&uri](const std::string &body) {
    coro_http_client client;
    return client.post(uri, body, req_content_type::form_url_encode).status;
  };

  CHECK(get_status(uri + "?" + at_limit) == 200);
  CHECK(handler_calls == 1);
  CHECK(get_status(uri + "?" + over_limit) == 400);
  CHECK(handler_calls == 1);
  CHECK(post_status(at_limit) == 200);
  CHECK(handler_calls == 2);
  CHECK(post_status(over_limit) == 413);
  CHECK(handler_calls == 2);

  server.stop();
}

TEST_CASE("test parse ranges") {
  bool is_valid = true;
  auto vec = parse_ranges("200-999", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{{200, 999}});

  vec = parse_ranges("-", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{{0, 9999}});

  vec = parse_ranges("-a", 10000, is_valid);
  CHECK(!is_valid);
  CHECK(vec.empty());

  vec = parse_ranges("--100", 10000, is_valid);
  CHECK(!is_valid);
  CHECK(vec.empty());

  vec = parse_ranges("abc", 10000, is_valid);
  CHECK(!is_valid);
  CHECK(vec.empty());

  is_valid = true;
  vec = parse_ranges("-900", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{{9100, 9999}});

  vec = parse_ranges("900", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{{900, 9999}});

  vec = parse_ranges("200-999, 2000-2499", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{{200, 999}, {2000, 2499}});

  vec = parse_ranges("200-999, 2000-2499, 9500-", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{
                   {200, 999}, {2000, 2499}, {9500, 9999}});

  vec = parse_ranges("", 10000, is_valid);
  CHECK(is_valid);
  CHECK(vec == std::vector<std::pair<int, int>>{{0, 9999}});
}

TEST_CASE("coro_io post") {
  auto t1 = async_simple::coro::syncAwait(coro_io::post([] {
  }));
  CHECK(!t1.hasError());
  auto t2 = async_simple::coro::syncAwait(coro_io::post([] {
    throw std::invalid_argument("e");
  }));
  CHECK(t2.hasError());

  auto t3 = async_simple::coro::syncAwait(coro_io::post([] {
    return 1;
  }));
  int r3 = t3.value();
  CHECK(r3 == 1);

  auto t4 = async_simple::coro::syncAwait(coro_io::post([] {
    throw std::invalid_argument("e");
    return 1;
  }));
  CHECK(t4.hasError());

  try {
    std::rethrow_exception(t4.getException());
  } catch (const std::exception &e) {
    CHECK(e.what() == std::string("e"));
    std::cout << e.what() << "\n";
  }
}

TEST_CASE("coro_server example, will block") {
  return;  // remove this line when you run the coro server.
  cinatra::coro_http_server server(std::thread::hardware_concurrency(), 19001);
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/", [](coro_http_request &req, coro_http_response &resp) {
        // response in io thread.
        std::this_thread::sleep_for(10ms);
        resp.set_status_and_content(cinatra::status_type::ok, "hello world");
      });

  server.set_http_handler<cinatra::GET>(
      "/coro",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          // coroutine in other thread.
          std::this_thread::sleep_for(10ms);
          resp.set_status_and_content(cinatra::status_type::ok, "hello world");
        });
        co_return;
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/echo", [](coro_http_request &req, coro_http_response &resp) {
        // response in io thread.
        resp.set_status_and_content(cinatra::status_type::ok, "hello world");
      });
  server.sync_start();
  CHECK(server.port() > 0);
}

template <typename View>
bool create_file(View filename, size_t file_size = 1024) {
  std::cout << "begin to open file: " << filename << "\n";
  std::ofstream out(filename, std::ios::binary);
  if (!out.is_open()) {
    std::cout << "open file: " << filename << " failed\n";
    return false;
  }
  std::cout << "open file: " << filename << " ok\n";
  std::string str(file_size, 'A');
  out.write(str.data(), str.size());
  return true;
}

TEST_CASE("test redirect") {
  coro_http_server server(1, 19001);
  server.set_http_handler<GET>(
      "/", [](coro_http_request &req, coro_http_response &resp) {
        resp.redirect("/test");
      });

  server.set_http_handler<GET>(
      "/test", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "redirect ok");
      });

  server.async_start();

  coro_http_client client{};
  auto result = client.get("http://127.0.0.1:19001/");
  CHECK(result.status == 302);
  for (auto [k, v] : result.resp_headers) {
    if (k == "Location") {
      auto r = client.get(std::string(v));
      CHECK(r.resp_body == "redirect ok");
      break;
    }
  }
}

TEST_CASE("test post") {
  cinatra::coro_http_server server(1, 19001);
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/echo",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        resp.set_status_and_content(status_type::ok,
                                    std::string(req.get_body()));
        co_return;
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client{};
  std::string str = "test";
  auto r =
      client.post("http://127.0.0.1:19001/echo", str, req_content_type::text);
  CHECK(r.status == 200);
  CHECK(r.resp_body == "test");

  r = client.post("/echo", "", req_content_type::text);
  CHECK(r.status == 200);
  CHECK(r.resp_body == "");
}

TEST_CASE("test multiple download") {
  coro_http_server server(1, 19001);
  server.set_http_handler<GET>(
      "/",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        // multipart_reader_t multipart(resp.get_conn());
        bool ok;
        if (ok = co_await resp.get_conn()->begin_multipart(); !ok) {
          co_return;
        }

        std::vector<std::string> vec{"hello", " world", " chunked"};

        for (auto &str : vec) {
          if (ok = co_await resp.get_conn()->write_multipart(str, "text/plain");
              !ok) {
            co_return;
          }
        }

        ok = co_await resp.get_conn()->end_multipart();
      });
  server.set_http_handler<GET>(
      "/multipart",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        bool ok;
        if (ok = co_await resp.get_conn()->begin_multipart(); !ok) {
          co_return;
        }

        std::vector<std::string> vec{"hello", " world", " multipart"};

        for (auto &str : vec) {
          if (ok = co_await resp.get_conn()->write_multipart(str, "text/plain");
              !ok) {
            co_return;
          }
        }

        ok = co_await resp.get_conn()->end_multipart();
      });

  server.async_start();

  coro_http_client client{};
  auto result = client.get("http://127.0.0.1:19001/");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world chunked");
  result = client.get("http://127.0.0.1:19001/multipart");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world multipart");
}

TEST_CASE("test range download") {
  create_file("range_test.txt", 64);
#ifdef ASIO_WINDOWS
#else
  create_file("中文测试.txt", 64);
  create_file(fs::path(u8"utf8中文.txt").string(), 64);
#endif
  std::cout << fs::current_path() << "\n";
  coro_http_server server(1, 19001);
  server.set_static_res_dir("", "");
  server.set_file_resp_format_type(file_resp_format_type::range);
  server.async_start();
  std::this_thread::sleep_for(300ms);

#ifdef ASIO_WINDOWS
#else
  {
    // test Chinese file name
    coro_http_client client{};
    std::string local_filename = "temp.txt";

    std::string base_uri = "http://127.0.0.1:19001/";
    std::string path = code_utils::url_encode("中文测试.txt");
    auto result = client.download(base_uri + path, local_filename);
    CHECK(result.status == 200);
    CHECK(fs::file_size(local_filename) == 64);
  }

  {
    coro_http_client client{};
    std::string local_filename = "temp1.txt";
    std::string base_uri = "http://127.0.0.1:19001/";
    std::string path =
        code_utils::url_encode(fs::path(u8"utf8中文.txt").string());
    auto result = client.download(base_uri + path, local_filename);
    CHECK(result.status == 200);
    CHECK(fs::file_size(local_filename) == 64);
  }
#endif

  coro_http_client client{};
  std::string filename = "test1.txt";
  std::error_code ec{};
  std::filesystem::remove(filename, ec);

  std::string uri = "http://127.0.0.1:19001/range_test.txt";
  resp_data result = async_simple::coro::syncAwait(
      client.async_download(uri, filename, "1-16"));
  CHECK(result.status == 206);
  CHECK(fs::file_size(filename) == 16);

  filename = "test2.txt";
  result = async_simple::coro::syncAwait(
      client.async_download(uri, filename, "0-63"));
  CHECK(result.status == 200);
  CHECK(fs::file_size(filename) == 64);

  filename = "test2.txt";
  result = async_simple::coro::syncAwait(
      client.async_download(uri, filename, "-10"));
  CHECK(result.status == 206);
  CHECK(fs::file_size(filename) == 10);

  filename = "test2.txt";
  result = async_simple::coro::syncAwait(
      client.async_download(uri, filename, "0-200"));
  CHECK(result.status == 200);
  CHECK(fs::file_size(filename) == 64);

  filename = "test3.txt";
  result = async_simple::coro::syncAwait(
      client.async_download(uri, filename, "100-200"));
  CHECK(result.status == 416);

  result = async_simple::coro::syncAwait(
      client.async_download(uri, filename, "aaa-200"));
  CHECK(result.status == 416);
}

class my_object {
 public:
  void normal(coro_http_request &req, coro_http_response &response) {
    response.set_status_and_content(status_type::ok, "ok");
  }

  async_simple::coro::Lazy<void> lazy(coro_http_request &req,
                                      coro_http_response &response) {
    response.set_status_and_content(status_type::ok, "ok lazy");
    co_return;
  }
};

TEST_CASE("set http handler") {
  cinatra::coro_http_server server(1, 19001);
  auto &router = server.get_router();
  auto &handlers = router.get_handlers();

  server.set_http_handler<cinatra::GET>(
      "/", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });
  CHECK(handlers.size() == 1);
  server.set_http_handler<cinatra::GET>(
      "/", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });
  CHECK(handlers.size() == 1);
  server.set_http_handler<cinatra::GET>(
      "/aa", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });
  CHECK(handlers.size() == 2);

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/bb", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });
  CHECK(handlers.size() == 4);

  cinatra::coro_http_server server2(1, 19001);
  server2.set_http_handler<cinatra::GET>(
      "/", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });

  auto &handlers2 = server2.get_router().get_handlers();
  CHECK(handlers2.size() == 1);

  my_object o{};
  // member function
  server2.set_http_handler<GET>("/test", &my_object::normal, o);
  server2.set_http_handler<GET>("/test_lazy", &my_object::lazy, o);
  CHECK(handlers2.size() == 2);

  auto coro_func =
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
    response.set_status_and_content(status_type::ok, "ok");
    co_return;
  };

  auto &coro_handlers = router.get_coro_handlers();
  server.set_http_handler<cinatra::GET>("/", coro_func);
  CHECK(coro_handlers.size() == 1);
  server.set_http_handler<cinatra::GET>("/", coro_func);
  CHECK(coro_handlers.size() == 1);
  server.set_http_handler<cinatra::GET>("/aa", coro_func);
  CHECK(coro_handlers.size() == 2);

  server.set_http_handler<cinatra::GET, cinatra::POST>("/bb", coro_func);
  CHECK(coro_handlers.size() == 4);
}

TEST_CASE("test server start and stop") {
  cinatra::coro_http_server server(1, 19000);
  auto future = server.async_start();

  for (size_t thread_count : {1, 3}) {
    cinatra::coro_http_server server2(thread_count, 19000);
    auto future2 = server2.async_start();
    future2.wait();
    auto ec = future2.value();
    CHECK(ec == asio::error::address_in_use);
  }
}

TEST_CASE("test server sync_start and stop") {
  asio::io_context client_context;
  asio::ip::tcp::acceptor reservation(client_context,
                                      {asio::ip::address_v4::loopback(), 0});
  const auto port = reservation.local_endpoint().port();
  reservation.close();
  cinatra::coro_http_server server(1, port, "127.0.0.1");

  std::promise<void> ready;
  auto readiness = ready.get_future();
  server.set_http_handler<GET>(
      "/ready", [&](coro_http_request &, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ready");
        // The accept operation was initiated after async_start initialized
        // the server's thread and accept state. Publish that initialization
        // before the other thread calls the non-thread-safe stop API.
        ready.set_value();
      });
  std::error_code ec;
  std::atomic<bool> finished{false};
  std::thread thd([&] {
    ec = server.sync_start();
    finished.store(true, std::memory_order_release);
  });
  asio::ip::tcp::socket peer(client_context);
  std::error_code connect_error;
  do {
    peer.connect({asio::ip::address_v4::loopback(), port}, connect_error);
    if (connect_error) {
      peer.close();
      std::this_thread::yield();
    }
  } while (connect_error && !finished.load(std::memory_order_acquire));
  if (connect_error) {
    thd.join();
    REQUIRE_FALSE(connect_error);
  }
  const std::string request = "GET /ready HTTP/1.1\r\nHost: localhost\r\n\r\n";
  asio::write(peer, asio::buffer(request));
  readiness.wait();
  server.stop();
  thd.join();
  CHECK(server.port() > 0);
  CHECK(ec == asio::error::operation_aborted);
}

TEST_CASE("server threads serve concurrent connections") {
  coro_http_server server(3, static_cast<unsigned short>(0),
                          std::string("127.0.0.1"), false);
  std::mutex mutex;
  std::unordered_set<std::thread::id> threads;
  server.set_http_handler<GET>(
      "/multi", [&](coro_http_request &, coro_http_response &resp) {
        {
          std::scoped_lock lock(mutex);
          threads.insert(std::this_thread::get_id());
        }
        resp.set_status_and_content(status_type::ok, "ok");
      });

  auto started = server.async_start();
  REQUIRE(server.port() != 0);
  REQUIRE(server.get_errc() == std::error_code{});

  const auto uri =
      "http://127.0.0.1:" + std::to_string(server.port()) + "/multi";
  std::vector<std::future<int>> requests;
  for (int i = 0; i < 120; ++i) {
    requests.push_back(std::async(std::launch::async, [uri] {
      coro_http_client client;
      return client.get(uri).status;
    }));
  }
  for (auto &request : requests) {
    CHECK(request.get() == 200);
  }
  CHECK(threads.size() == 3);

  server.stop();
  started.wait();
  CHECK(started.value() == asio::error::operation_aborted);
}

TEST_CASE("server shutdown drains accept loops") {
  for (size_t thread_count : {1, 3, 8}) {
    for (int iteration = 0; iteration < 10; ++iteration) {
      coro_http_server server(thread_count, static_cast<unsigned short>(0),
                              std::string("127.0.0.1"), false);
      auto started = server.async_start();
      asio::io_context context;
      std::vector<asio::ip::tcp::socket> clients;
      if (iteration % 2 != 0) {
        for (int i = 0; i < 8; ++i) {
          clients.emplace_back(context);
          clients.back().connect(
              {asio::ip::make_address("127.0.0.1"), server.port()});
        }
        auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (server.connection_count() != clients.size() &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(server.connection_count() == clients.size());
      }

      server.stop();
      started.wait();
      CHECK(started.value() == asio::error::operation_aborted);
    }
  }
}

#ifdef INJECT_FOR_HTTP_SEVER_TEST
TEST_CASE("listener failure stops all acceptors") {
  // Fail only the first loop, then fail every loop.
  using failure_mode = coro_http_server::accept_failure_mode;
  for (auto mode : {failure_mode::first, failure_mode::all}) {
    coro_http_server server(3, static_cast<unsigned short>(0),
                            std::string("127.0.0.1"), false);
    server.set_accept_exception(mode);
    auto started = server.async_start();
    started.wait();
    const auto expected = std::make_error_code(std::errc::io_error);
    CHECK(started.value() == expected);
    CHECK(server.get_errc() == expected);
    server.stop();
  }
}

#endif

TEST_CASE("shutdown drains handlers awaiting off-thread work") {
  bool external = false;
  bool tls = false;
  SUBCASE("owned context") {}
  SUBCASE("external context") { external = true; }
#ifdef CINATRA_ENABLE_SSL
  SUBCASE("owned context with TLS") { tls = true; }
  SUBCASE("external context with TLS") {
    external = true;
    tls = true;
  }
#endif

  asio::io_context context(1);
  auto work = asio::make_work_guard(context);
  std::thread io_thread([&] {
    context.run();
  });
  auto server =
      external ? std::make_unique<coro_http_server>(context, 0, "127.0.0.1")
               : std::make_unique<coro_http_server>(1, 0, "127.0.0.1");
  std::promise<void> entered, release, worker_finished;
  auto entered_future = entered.get_future();
  auto release_future = release.get_future().share();
  auto worker_future = worker_finished.get_future();
  auto *worker = coro_io::get_global_block_executor();
  std::weak_ptr<coro_http_connection> connection;
  std::atomic<bool> resumed_on_socket_executor{false};
  server->set_http_handler<GET>(
      "/test/{}/{}",
      [&](coro_http_request &req,
          coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        connection = req.get_conn()->shared_from_this();
        co_await coro_io::post(
            [&] {
              entered.set_value();
              release_future.wait();
            },
            worker);
        resumed_on_socket_executor = req.get_conn()
                                         ->get_executor()
                                         ->context()
                                         .get_executor()
                                         .running_in_this_thread();
        resp.set_status_and_content(status_type::ok, "ok");
      });
#ifdef CINATRA_ENABLE_SSL
  const auto cert_dir =
      fs::path(__FILE__).parent_path().parent_path() / "include/cinatra";
  if (tls) {
    server->init_ssl((cert_dir / "server.crt").string(),
                     (cert_dir / "server.key").string(), "test");
  }
#endif
  auto started = server->async_start();
  asio::io_context client_context;
  asio::ip::tcp::socket peer(client_context);
  peer.connect({asio::ip::address_v4::loopback(), server->port()});
  std::string request = "GET /test/a/b HTTP/1.1\r\nHost: localhost\r\n\r\n";
#ifdef CINATRA_ENABLE_SSL
  asio::ssl::context ssl_context(asio::ssl::context::tls_client);
  asio::ssl::stream<asio::ip::tcp::socket &> ssl_peer(peer, ssl_context);
  if (tls) {
    ssl_peer.handshake(asio::ssl::stream_base::client);
    asio::write(ssl_peer, asio::buffer(request));
  }
  else
#endif
  {
    asio::write(peer, asio::buffer(request));
  }
  entered_future.wait();
  auto stopped = std::async(std::launch::async, [&] {
    server->stop();
  });

  // Observe socket closure while the handler is held at an explicit barrier.
  char byte;
  std::error_code ec;
#ifdef CINATRA_ENABLE_SSL
  if (tls) {
    ssl_peer.read_some(asio::buffer(&byte, 1), ec);
  }
  else
#endif
  {
    peer.read_some(asio::buffer(&byte, 1), ec);
  }
  CHECK(ec);
  if (external) {
    // The handler must be able to resume on its socket executor even after
    // the server is gone. Release the worker only after destruction.
    auto status = stopped.wait_for(2s);
    CHECK(status == std::future_status::ready);
    if (status == std::future_status::ready) {
      server.reset();
    }
  }
  else {
    CHECK(stopped.wait_for(100ms) == std::future_status::timeout);
  }
  work.reset();
  release.set_value();
  // This marker runs after the blocked worker callback has returned.
  asio::post(worker->get_asio_executor(), [&] {
    worker_finished.set_value();
  });
  worker_future.wait();
  stopped.get();
  io_thread.join();
  CHECK(resumed_on_socket_executor);
  CHECK(connection.expired());
}

TEST_CASE("get post") {
  cinatra::coro_http_server server(1, 19001);
  server.set_shrink_to_fit(true);
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/test", [](coro_http_request &req, coro_http_response &resp) {
        auto value = req.get_header_value("connection");
        CHECK(!value.empty());

        auto value1 = req.get_header_value("connection1");
        CHECK(value1.empty());

        auto value2 = req.get_query_value("aa");
        CHECK(value2 == "1");

        auto value3 = req.get_query_value("bb");
        CHECK(value3 == "test");

        auto value4 = req.get_query_value("cc");
        CHECK(value4.empty());

        auto headers = req.get_headers();
        CHECK(!headers.empty());

        auto queries = req.get_queries();
        CHECK(!queries.empty());

        resp.set_keepalive(true);
        resp.set_status_and_content(cinatra::status_type::ok, "hello world");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/test1", [](coro_http_request &req, coro_http_response &resp) {
        CHECK(req.get_method() == "POST");
        CHECK(req.get_url() == "/test1");
        CHECK(req.get_conn()->local_address() == "127.0.0.1:19001");
        CHECK(req.get_conn()->remote_address().find("127.0.0.1:") !=
              std::string::npos);
        CHECK(req.get_conn()->remote_address().find("127.0.0.1:") !=
              std::string::npos);
        resp.add_header("Host", "Cinatra");
        resp.set_status_and_content(cinatra::status_type::ok, "hello world");
      });

  server.set_http_handler<cinatra::GET>(
      "/test_coro",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&] {
          resp.set_status(cinatra::status_type::ok);
          resp.set_content("hello world in coro");
        });
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/empty", [](coro_http_request &req, coro_http_response &resp) {
        resp.add_header("Host", "Cinatra");
        resp.set_status_and_content(cinatra::status_type::ok, "");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/close", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_keepalive(false);
        resp.set_status_and_content(cinatra::status_type::ok, "hello");
        resp.get_conn()->close();
        auto s = req.get_conn()->local_address();
        CHECK(s.empty());
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client{};
  resp_data result;
  result = client.get("http://127.0.0.1:19001/test?aa=1&bb=test");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world");

  result =
      client.post("http://127.0.0.1:19001/test1", "", req_content_type::text);
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world");

  result = client.get("http://127.0.0.1:19001/test_coro");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world in coro");

  result = client.get("http://127.0.0.1:19001/not_exist");
  CHECK(result.status == 404);

  result = client.get("http://127.0.0.1:19001/empty");
  CHECK(result.status == 200);
  auto &headers = result.resp_headers;
  auto it =
      std::find_if(headers.begin(), headers.end(), [](http_header &header) {
        return header.name == "Host" && header.value == "Cinatra";
      });
  CHECK(it != headers.end());
  CHECK(result.resp_body.empty());

  client.add_header("Connection", "close");
  result = client.get("http://127.0.0.1:19001/close");
  CHECK(result.status != 200);

  server.stop();
}

TEST_CASE("test alias") {
  http_server server(1, 19001);
  server.set_http_handler<GET>("/", [](request &req, response &resp) {
    resp.set_status_and_content(status_type::ok, "ok");
  });
  server.async_start();
  std::this_thread::sleep_for(300ms);

  coro_http_client client{};
  auto result = client.get("http://127.0.0.1:19001/");
  CHECK(result.resp_body == "ok");
}

struct log_t {
  bool before(coro_http_request &, coro_http_response &) {
    std::cout << "before log" << std::endl;
    return true;
  }

  bool after(coro_http_request &, coro_http_response &res) {
    std::cout << "after log" << std::endl;
    res.add_header("aaaa", "bbcc");
    return true;
  }
};

struct check_t {
  bool before(coro_http_request &, coro_http_response &) {
    std::cout << "check before" << std::endl;
    return true;
  }
};

struct check_t1 {
  bool before(coro_http_request &, coro_http_response &resp) {
    std::cout << "check1 before" << std::endl;
    resp.set_status_and_content(status_type::bad_request, "check failed");
    return false;
  }
};

struct get_data {
  bool before(coro_http_request &req, coro_http_response &res) {
    req.set_aspect_data("hello", "world");
    return true;
  }
};

TEST_CASE("test aspects") {
  coro_http_server server(1, 19001);
  server.set_static_res_dir("", "");
  server.set_max_size_of_cache_files(100);
  create_file("test_aspect.txt", 64);  // in cache
  create_file("test_file.txt", 200);   // not in cache

  server.set_static_res_dir("", "", log_t{}, check_t{});
  server.set_http_handler<GET, POST>(
      "/",
      [](coro_http_request &req, coro_http_response &resp) {
        resp.add_header("aaaa", "bbcc");
        resp.set_status_and_content(status_type::ok, "ok");
      },
      log_t{}, check_t{});

  server.set_http_handler<GET, POST>(
      "/aspect",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        auto &val = req.get_aspect_data();
        CHECK(val[0] == "hello");
        CHECK(val[1] == "world");
        resp.set_status_and_content(status_type::ok, "ok");
        co_return;
      },
      get_data{});
  server.set_http_handler<GET, POST>(
      "/check1",
      [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "ok");
      },
      check_t1{}, log_t{});
  server.async_start();

  coro_http_client client{};
  auto result = client.get("http://127.0.0.1:19001/");

  auto check = [](auto &result) {
    bool has_str = false;
    for (auto [k, v] : result.resp_headers) {
      if (k == "aaaa") {
        if (v == "bbcc") {
          has_str = true;
        }
        break;
      }
    }
    CHECK(has_str);
  };

  check(result);

  result = client.get("http://127.0.0.1:19001/test_aspect.txt");
  CHECK(result.status == 200);

  result = client.get("http://127.0.0.1:19001/test_file.txt");
  CHECK(result.status == 200);

  result = client.get("http://127.0.0.1:19001/aspect");
  CHECK(result.status == 200);

  result = client.get("http://127.0.0.1:19001/check1");
  CHECK(result.status == 400);
}

TEST_CASE("use out context") {
  asio::io_context out_ctx;
  auto work = asio::make_work_guard(out_ctx);
  std::thread thd([&] {
    out_ctx.run();
  });

  cinatra::coro_http_server server(out_ctx, 19001);
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/out_ctx", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "use out ctx");
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  {
    coro_http_client client1{};
    auto result = client1.get("http://127.0.0.1:19001/out_ctx");
    CHECK(result.status == 200);
    CHECK(result.resp_body == "use out ctx");
  }

  server.stop();
  CHECK(server.connection_count() == 0);

  work.reset();
  thd.join();
}

TEST_CASE("delay reply, server stop, form-urlencode, qureies, throw") {
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/delay2",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        resp.set_delay(true);
        std::this_thread::sleep_for(200ms);
        resp.set_status_and_content(status_type::ok, "delay reply in coro");
        co_await resp.get_conn()->reply();
      });

  server.set_http_handler<cinatra::POST>(
      "/form-urlencode", [](coro_http_request &req, coro_http_response &resp) {
        CHECK(req.get_body() == "theCityName=58367&aa=%22bbb%22");
        CHECK(req.get_query_value("theCityName") == "58367");
        CHECK(req.get_decode_query_value("aa") == "\"bbb\"");
        CHECK(req.get_decode_query_value("no_such-key").empty());
        CHECK(!req.is_upgrade());
        resp.set_status_and_content(status_type::ok, "form-urlencode");
      });

  server.set_http_handler<cinatra::GET>(
      "/throw", [](coro_http_request &req, coro_http_response &resp) {
        CHECK(req.get_boundary().empty());
        throw std::invalid_argument("invalid arguments");
        resp.set_status_and_content(status_type::ok, "ok");
      });
  server.set_http_handler<cinatra::GET>(
      "/coro_throw",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_boundary().empty());
        throw std::invalid_argument("invalid arguments");
        resp.set_status_and_content(status_type::ok, "ok");
        co_return;
      });
  server.set_http_handler<cinatra::GET>(
      "/throw1", [](coro_http_request &req, coro_http_response &resp) {
        CHECK(req.get_boundary().empty());
        throw 1;
        resp.set_status_and_content(status_type::ok, "ok");
      });
  server.set_http_handler<cinatra::GET>(
      "/coro_throw1",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_boundary().empty());
        throw 1;
        resp.set_status_and_content(status_type::ok, "ok");
        co_return;
      });

  server.async_start();

  resp_data result;
  coro_http_client client1{};
  result = client1.get("http://127.0.0.1:19001/delay2");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "delay reply in coro");

  result = client1.post("http://127.0.0.1:19001/form-urlencode",
                        "theCityName=58367&aa=%22bbb%22",
                        req_content_type::form_url_encode);
  CHECK(result.status == 200);
  CHECK(result.resp_body == "form-urlencode");

  result = client1.get("http://127.0.0.1:19001/throw");
  CHECK(result.status == 503);
  CHECK(result.resp_body == "invalid arguments");

  result = client1.get("http://127.0.0.1:19001/coro_throw");
  CHECK(result.status == 503);
  CHECK(result.resp_body == "invalid arguments");

  result = client1.get("http://127.0.0.1:19001/throw1");
  CHECK(result.status == 503);
  CHECK(result.resp_body == "unknown exception");

  result = client1.get("http://127.0.0.1:19001/coro_throw1");
  CHECK(result.status == 503);
  CHECK(result.resp_body == "unknown exception");

  server.stop();
  std::cout << "ok\n";
}

async_simple::coro::Lazy<resp_data> chunked_upload1(coro_http_client &client) {
  std::string filename = "test.txt";
  create_file(filename, 1010);

  coro_io::coro_file file{};
  file.open(filename, std::ios::in);

  std::string buf;
  detail::resize(buf, 100);

  auto fn = [&file, &buf]() -> async_simple::coro::Lazy<read_result> {
    auto [ec, size] = co_await file.async_read(buf.data(), buf.size());
    co_return read_result{{buf.data(), buf.size()}, file.eof(), ec};
  };

  auto result = co_await client.async_upload_chunked(
      "http://127.0.0.1:19001/chunked"sv, http_method::POST, std::move(fn));
  co_return result;
}

TEST_CASE("chunked request") {
  cinatra::coro_http_server server(1, 19001);
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/chunked",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        assert(req.get_content_type() == content_type::chunked);
        chunked_result result{};
        std::string content;

        while (true) {
          result = co_await req.get_conn()->read_chunked();
          auto size = req.get_conn()->available();
          if (result.ec) {
            co_return;
          }
          if (result.eof) {
            CHECK(size == 0);
            break;
          }
          CHECK(size >= 0);
          content.append(result.data);
        }

        std::cout << "content size: " << content.size() << "\n";
        std::cout << content << "\n";
        resp.set_format_type(format_type::chunked);
        resp.set_status_and_content(status_type::ok, "chunked ok");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/write_chunked",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        resp.set_format_type(format_type::chunked);
        bool ok;
        if (ok = co_await resp.get_conn()->begin_chunked(); !ok) {
          co_return;
        }

        std::vector<std::string> vec{"hello", " world", " ok"};

        for (auto &str : vec) {
          if (ok = co_await resp.get_conn()->write_chunked(str); !ok) {
            co_return;
          }
        }

        ok = co_await resp.get_conn()->end_chunked();
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client{};
  auto r = async_simple::coro::syncAwait(chunked_upload1(client));
  CHECK(r.status == 200);
  CHECK(r.resp_body == "chunked ok");

  auto ss = std::make_shared<std::stringstream>();
  *ss << "hello world";
  auto result = async_simple::coro::syncAwait(client.async_upload_chunked(
      "http://127.0.0.1:19001/chunked"sv, http_method::POST, ss));
  CHECK(result.status == 200);
  CHECK(result.resp_body == "chunked ok");

  result = client.get("http://127.0.0.1:19001/write_chunked");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world ok");
}

TEST_CASE("test websocket with chunked") {
  int ws_chunk_size = 100;
  cinatra::coro_http_server server(1, 19001);
  server.set_http_handler<cinatra::GET>(
      "/ws_source",
      [ws_chunk_size](coro_http_request &req, coro_http_response &resp)
          -> async_simple::coro::Lazy<void> {
        CHECK(req.get_content_type() == content_type::websocket);
        std::string out_str;
        websocket_result result{};
        while (!result.eof) {
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            break;
          }

          if (result.type == ws_frame_type::WS_CLOSE_FRAME) {
            std::cout << "close frame\n";
            CHECK(result.data.empty());
            break;
          }

          std::cout << result.data.size() << "\n";

          if (result.data.size() < ws_chunk_size) {
            CHECK(result.data.size() == 24);
            CHECK(result.eof);
          }
          else {
            CHECK(result.data.size() == ws_chunk_size);
            CHECK(!result.eof);
          }
          out_str.append(result.data);

          auto ec = co_await req.get_conn()->write_websocket(result.data);
          if (ec) {
            continue;
          }
        }

        CHECK(out_str.size() == 1024);
        std::cout << out_str << "\n";
      });
  server.async_start();

  coro_http_client client{};
  async_simple::coro::syncAwait(
      client.connect("ws://127.0.0.1:19001/ws_source"));

  std::string filename = "test.tmp";
  create_file(filename);
  std::ifstream in(filename, std::ios::binary);

  std::string str;
  str.resize(ws_chunk_size);

  auto source_fn = [&]() -> async_simple::coro::Lazy<read_result> {
    size_t size = in.read(str.data(), str.size()).gcount();
    bool eof = in.eof();
    co_return read_result{{str.data(), size}, eof};
  };

  async_simple::coro::syncAwait(
      client.write_websocket(std::move(source_fn), opcode::binary));

  auto data = async_simple::coro::syncAwait(client.read_websocket());
  if (data.net_err) {
    std::cout << "ws_msg net error " << data.net_err.message() << "\n";
    return;
  }

  size_t msg_len = data.resp_body.size();

  std::cout << "ws msg len: " << msg_len << std::endl;
  CHECK(!data.resp_body.empty());
  std::this_thread::sleep_for(300ms);
  server.stop();
}

TEST_CASE("test websocket") {
  cinatra::coro_http_server server(1, 8003);
  server.set_http_handler<cinatra::GET>(
      "/ws_echo",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_content_type() == content_type::websocket);
        std::ofstream out_file("test.temp", std::ios::binary);
        websocket_result result{};
        while (true) {
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            out_file.close();
            break;
          }

          if (result.type == ws_frame_type::WS_CLOSE_FRAME) {
            std::cout << "close frame\n";
            out_file.close();
            break;
          }

          if (result.type == ws_frame_type::WS_TEXT_FRAME ||
              result.type == ws_frame_type::WS_BINARY_FRAME) {
            CHECK(!result.data.empty());
            std::cout << result.data << "\n";
            out_file << result.data;
          }
          else {
            std::cout << result.data << "\n";
            if (result.type == ws_frame_type::WS_PING_FRAME ||
                result.type == ws_frame_type::WS_PONG_FRAME) {
              std::cout << "ping or pong msg\n";
              // ping pong frame just need to continue, no need echo anything,
              // because framework has reply ping/pong to client automatically.
              continue;
            }
            else {
              // error frame
              break;
            }
          }

          auto ec = co_await req.get_conn()->write_websocket(result.data);
          if (ec) {
            break;
          }
        }
      });
  server.async_start();
  std::this_thread::sleep_for(200ms);  // wait for server handle all messages

  auto lazy = []() -> async_simple::coro::Lazy<void> {
    coro_http_client client{};
    auto ret = co_await client.connect("ws://127.0.0.1:8003/ws_echo");
    if (ret.status != 101) {
      std::cout << ret.net_err.message() << "\n";
    }
    CHECK(ret.status == 101);
    co_await client.write_websocket(std::string_view("test2fdsaf"),
                                    opcode::binary);
    auto data = co_await client.read_websocket();
    CHECK(data.resp_body == "test2fdsaf");
    co_await client.write_websocket("test_ws");
    data = co_await client.read_websocket();
    CHECK(data.resp_body == "test_ws");
    co_await client.write_websocket("PING", opcode::ping);
    data = co_await client.read_websocket();
    CHECK(data.resp_body == "PING");
    co_await client.write_websocket("", opcode::ping);
    data = co_await client.read_websocket();
    CHECK(data.resp_body == "");
    co_await client.write_websocket("PONG", opcode::pong);
    data = co_await client.read_websocket();
    CHECK(data.resp_body == "PONG");
    co_await client.write_websocket_close("normal close");
    data = co_await client.read_websocket();
    CHECK(data.resp_body == "normal close");
    CHECK(data.net_err == asio::error::eof);
  };

  async_simple::coro::syncAwait(lazy());
}

TEST_CASE("check small ws file") {
  std::string filename = "test.temp";
  std::error_code ec;
  size_t file_size = std::filesystem::file_size(filename, ec);
  if (ec) {
    return;
  }
  std::ifstream file(filename, std::ios::binary);
  if (!file) {
    return;
  }
  std::string str;
  str.resize(file_size);

  file.read(str.data(), str.size());
  CHECK(str == "test2fdsaftest_ws");
  std::filesystem::remove(filename, ec);
}

TEST_CASE("test websocket binary data") {
  cinatra::coro_http_server server(1, 19001);
  server.set_http_handler<cinatra::GET>(
      "/short_binary",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_content_type() == content_type::websocket);
        websocket_result result{};
        while (true) {
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            break;
          }

          if (result.type == ws_frame_type::WS_CLOSE_FRAME) {
            std::cout << "close frame\n";
            CHECK(result.data.empty());
            break;
          }

          if (result.type == ws_frame_type::WS_BINARY_FRAME) {
            CHECK(result.data.size() == 127);
          }
        }
      });
  server.set_http_handler<cinatra::GET>(
      "/medium_binary",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_content_type() == content_type::websocket);
        websocket_result result{};
        while (true) {
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            break;
          }

          if (result.type == ws_frame_type::WS_CLOSE_FRAME) {
            std::cout << "close frame\n";
            CHECK(result.data.empty());
            break;
          }

          if (result.type == ws_frame_type::WS_BINARY_FRAME) {
            CHECK(result.data.size() == 65535);
          }
        }
      });
  server.set_http_handler<cinatra::GET>(
      "/long_binary",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_content_type() == content_type::websocket);
        websocket_result result{};
        while (true) {
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            break;
          }

          if (result.type == ws_frame_type::WS_CLOSE_FRAME) {
            std::cout << "close frame\n";
            CHECK(result.data.empty());
            break;
          }

          if (result.type == ws_frame_type::WS_BINARY_FRAME) {
            CHECK(result.data.size() == 65536);
          }
        }
      });
  server.async_start();

  auto client1 = std::make_shared<coro_http_client>();
  async_simple::coro::syncAwait(
      client1->connect("ws://127.0.0.1:19001/short_binary"));

  std::string short_str(127, 'A');
  async_simple::coro::syncAwait(
      client1->write_websocket(std::move(short_str), opcode::binary));

  auto client2 = std::make_shared<coro_http_client>();
  async_simple::coro::syncAwait(
      client2->connect("ws://127.0.0.1:19001/medium_binary"));

  std::string medium_str(65535, 'A');
  async_simple::coro::syncAwait(
      client2->write_websocket(std::move(medium_str), opcode::binary));

  auto client3 = std::make_shared<coro_http_client>();
  async_simple::coro::syncAwait(
      client3->connect("ws://127.0.0.1:19001/long_binary"));

  std::string long_str(65536, 'A');
  async_simple::coro::syncAwait(
      client3->write_websocket(std::move(long_str), opcode::binary));

  async_simple::coro::syncAwait(client1->write_websocket_close());
  async_simple::coro::syncAwait(client2->write_websocket_close());
  async_simple::coro::syncAwait(client3->write_websocket_close());
}

TEST_CASE("check connecton timeout") {
  cinatra::coro_http_server server(1, 19001);
  server.set_check_duration(std::chrono::microseconds(600));
  server.set_timeout_duration(std::chrono::microseconds(500));
  server.set_http_handler<cinatra::GET>(
      "/", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;
  client.get("http://127.0.0.1:19001/");

  // wait for timeout, the timeout connections will be removed by server.
  std::this_thread::sleep_for(std::chrono::seconds(1));
  CHECK(server.connection_count() == 0);
}

TEST_SUITE_BEGIN("server_shutdown");

TEST_CASE("request_stop from an owned pool HTTP handler") {
  for (size_t workers : {1, 3}) {
    for (bool refresh : {false, true}) {
      CAPTURE(workers);
      CAPTURE(refresh);
      std::promise<void> requested;
      auto returned = requested.get_future();
      coro_http_server server(workers, 0, "127.0.0.1", false);
      if (refresh) {
        server.set_cache_refresh_interval(1h);
      }
      server.set_http_handler<GET>(
          "/", [&](coro_http_request &, coro_http_response &resp) {
            resp.set_delay(true);
            server.request_stop();
            server.request_stop();
            requested.set_value();
          });

      auto started = server.async_start();
      REQUIRE(!server.get_errc());
      asio::io_context client;
      asio::ip::tcp::socket peer(client);
      peer.connect({asio::ip::address_v4::loopback(), server.port()});
      const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
      asio::write(peer, asio::buffer(request));

      // The handler and all accept loops must finish without help from
      // stop(). CTest bounds the entire suite, including the final join.
      returned.wait();
      started.wait();
      CHECK(started.value() == asio::error::operation_aborted);
      CHECK(server.connection_count() == 0);
      server.stop();
      server.stop();
    }
  }
}

TEST_CASE("request_stop before start is idempotent") {
  coro_http_server server(1, 0, "127.0.0.1", false);
  server.set_cache_refresh_interval(1h);
  server.request_stop();
  server.request_stop();
  auto started = server.async_start();
  REQUIRE(started.hasResult());
  CHECK(started.value() == asio::error::operation_aborted);
  server.stop();
}

TEST_CASE("stop on the only external io_context runner") {
  bool listen = false;
  bool refresh = false;
  bool from_handler = false;
  SUBCASE("pending cache timer") { refresh = true; }
  SUBCASE("pending accept") { listen = true; }
  SUBCASE("pending accept and cache timer") { listen = refresh = true; }
  SUBCASE("inside an HTTP handler") { listen = refresh = from_handler = true; }

  asio::io_context context;
  auto server = std::make_unique<coro_http_server>(context, 0, "127.0.0.1");
  std::promise<void> stopped;
  auto done = stopped.get_future();
  bool still_running = false;
  auto stop = [&] {
    server->stop();
    server.reset();
    asio::post(context, [&] {
      still_running = true;
    });
    stopped.set_value();
  };
  if (refresh) {
    server->set_cache_refresh_interval(1h);
  }
  if (from_handler) {
    server->set_http_handler<GET>(
        "/", [&](coro_http_request &, coro_http_response &resp) {
          resp.set_delay(true);
          stop();
        });
  }
  std::optional<async_simple::Future<std::error_code>> started;
  if (listen) {
    started.emplace(server->async_start());
    REQUIRE(!server->get_errc());
  }
  asio::ip::tcp::socket peer(context);
  if (from_handler) {
    peer.connect({asio::ip::address_v4::loopback(), server->port()});
    std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    asio::write(peer, asio::buffer(request));
  }
  else {
    asio::post(context, stop);
  }
  std::thread runner([&] {
    context.run();
  });
  // If stop() waits for its own executor, let a second runner drain the
  // pending completions so the regression fails without hanging the suite.
  const auto status = done.wait_for(2s);
  if (status != std::future_status::ready) {
    context.run();
  }
  runner.join();
  CHECK(status == std::future_status::ready);
  CHECK(still_running);
  if (started) {
    REQUIRE(started->hasResult());
    CHECK(started->value() == asio::error::operation_aborted);
  }
}

TEST_CASE("stop before start prevents opening a listener") {
  asio::io_context context;
  auto check = [](coro_http_server &server) {
    server.stop();
    auto started = server.async_start();
    REQUIRE(started.hasResult());
    CHECK(started.value() == asio::error::operation_aborted);
    CHECK(server.port() == 0);
  };
  SUBCASE("external context") {
    coro_http_server server(context, 0, "127.0.0.1");
    check(server);
  }
  SUBCASE("owned pool") {
    coro_http_server server(1, 0, "127.0.0.1", false);
    check(server);
  }
}

TEST_CASE("external listener destroyed before the first dispatch") {
  asio::io_context context;
  {
    coro_http_server server(context, 0, "127.0.0.1");
    auto started = server.async_start();
    REQUIRE(!server.get_errc());
    asio::ip::tcp::socket peer(context);
    peer.connect({asio::ip::address_v4::loopback(), server.port()});
    server.stop();
    REQUIRE(started.hasResult());
    CHECK(started.value() == asio::error::operation_aborted);
    CHECK(server.connection_count() == 0);
  }
  CHECK(context.run() > 0);
}

#ifdef INJECT_FOR_HTTP_SEVER_TEST
TEST_CASE("external listener failure completes the start future once") {
  asio::io_context context;
  coro_http_server server(context, 0, "127.0.0.1");
  server.set_accept_exception(coro_http_server::accept_failure_mode::first);
  auto started = server.async_start();
  REQUIRE(started.hasResult());
  CHECK(started.value() == std::make_error_code(std::errc::io_error));
  server.stop();
  CHECK(context.poll() == 0);
}

TEST_CASE("cache refresh worker completes after server destruction") {
  asio::io_context context;
  asio::io_context worker;
  {
    coro_http_server server(context, 0, "127.0.0.1");
    server.set_cache_worker_for_test(worker);
    server.set_cache_refresh_interval(0ms);
    REQUIRE(context.run_one() == 1);
  }
  CHECK(worker.run() == 1);
  context.restart();
  CHECK(context.poll() == 0);
}

TEST_CASE("destroy server with queued check timer completion") {
  asio::io_context context;
  auto server = std::make_unique<coro_http_server>(context, 0, "127.0.0.1");
  server->defer_check_timer_completion();
  server->set_check_duration(0ms);
  server->set_timeout_duration(1s);

  // Run the actual expiry, leaving its successful handler queued. Destroy
  // the server before the next dispatch, then verify it did not rearm.
  REQUIRE(context.run_one() == 1);
  server.reset();
  CHECK(context.run_one() == 1);
  CHECK(context.stopped());
}
#endif

TEST_CASE("queued connection quit after external server destruction") {
  asio::io_context context(1);
  auto server = std::make_unique<coro_http_server>(context, 0, "127.0.0.1");
  std::shared_ptr<coro_http_connection> conn;
  server->set_http_handler<GET>(
      "/", [&](coro_http_request &req, coro_http_response &resp) {
        conn = req.get_conn()->shared_from_this();
        resp.set_status_and_content(status_type::ok, "ok");
      });

  auto started = server->async_start();
  REQUIRE(!server->get_errc());
  std::thread runner([&] {
    context.run();
  });
  coro_http_client client;
  auto result =
      client.get("http://127.0.0.1:" + std::to_string(server->port()) + "/");
  // Pause dispatch before stop() queues close(false). No other thread
  // will run the context until we restart it after destruction.
  context.stop();
  runner.join();
  server->stop();
  CHECK(result.status == 200);
  REQUIRE(started.hasResult());
  CHECK(started.value() == asio::error::operation_aborted);
  CHECK(server->connection_count() == 0);
  REQUIRE(conn);
  REQUIRE_FALSE(conn->has_closed());

  // Queue a close that does invoke the quit callback, then release the
  // server and our last connection reference before dispatching it.
  std::weak_ptr<coro_http_connection> pending = conn;
  conn->close();
  conn.reset();
  server.reset();
  CHECK_FALSE(pending.expired());
  context.restart();
  context.run();
  CHECK(pending.expired());
}

TEST_CASE("destroy connection without explicit close") {
  asio::io_context context;
  coro_io::ExecutorWrapper<> executor(context.get_executor());
  coro_http_router router;
  bool notified = false;
  {
    auto conn = std::make_shared<coro_http_connection>(
        &executor, asio::ip::tcp::socket(context), router);
    conn->set_quit_callback(
        [&](uint64_t) {
          notified = true;
        },
        1);
  }
  context.poll();
  CHECK_FALSE(notified);
}

TEST_CASE("destroy server after explicit stop with external context") {
  asio::io_context context;
  auto work = asio::make_work_guard(context);
  std::thread runner([&] {
    context.run();
  });

  {
    coro_http_server server(context, 0, "127.0.0.1");
    server.set_cache_refresh_interval(1h);
    auto started = server.async_start();
    CHECK(!server.get_errc());
    server.stop();
    started.wait();
    CHECK(started.value() == asio::error::operation_aborted);
    // The destructor calls stop() again without an owned pool.
  }

  bool ran = false;
  asio::post(context, [&] {
    ran = true;
  });
  work.reset();
  runner.join();
  CHECK(ran);
}

TEST_CASE("destroy never started server with cache refresh enabled") {
  for (int iteration = 0; iteration < 5; ++iteration) {
    coro_http_server server(1, static_cast<unsigned short>(0),
                            std::string("127.0.0.1"), false);
    server.set_cache_refresh_interval(std::chrono::seconds(5));
    server.set_timeout_duration(1s);
    // never calls async_start or sync_start
  }
}

TEST_SUITE_END();

TEST_CASE("test websocket with different message size") {
  cinatra::coro_http_server server(1, 9008);
  server.set_http_handler<cinatra::GET>(
      "/ws_echo1",
      [](cinatra::coro_http_request &req,
         cinatra::coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        REQUIRE(req.get_content_type() == cinatra::content_type::websocket);
        cinatra::websocket_result result{};

        while (true) {
          req.get_conn()->set_ws_max_size(
              70000);  // default max size 8M, you can control the size.
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            break;
          }

          if (result.type == cinatra::ws_frame_type::WS_CLOSE_FRAME) {
            REQUIRE(result.data.empty());
            break;
          }

          auto ec = co_await req.get_conn()->write_websocket(result.data);
          if (ec) {
            break;
          }
        }
      });
  server.async_start();

  auto lazy = [](std::string str) -> async_simple::coro::Lazy<void> {
    coro_http_client client{};
    auto ret = co_await client.connect("ws://127.0.0.1:9008/ws_echo1");
    if (ret.status != 101) {
      std::cout << ret.net_err.message() << "\n";
    }

    CHECK(ret.status == 101);
    co_await client.write_websocket(str);
    auto data = co_await client.read_websocket();
    CHECK(data.status == 200);
    CHECK(data.resp_body.size() == str.size());
    co_await client.write_websocket_close();
    data = co_await client.read_websocket();
    CHECK(data.resp_body.empty());
    CHECK(data.net_err == asio::error::eof);
  };

  SUBCASE("medium message - 16 bit length") {
    std::string medium_message(
        65535, 'x');  // 65,535 'x' characters for the medium message test.

    async_simple::coro::syncAwait(lazy(medium_message));
  }

  SUBCASE("large message - 64 bit length") {
    std::string large_message(
        70000, 'x');  // 70,000 'x' characters for the large message test.

    async_simple::coro::syncAwait(lazy(large_message));
  }

  server.stop();
  std::cout << "server stop" << std::endl;
}

#ifdef CINATRA_ENABLE_SSL
TEST_CASE("test ssl server") {
  cinatra::coro_http_server server(1, 19001);
  std::cout << std::filesystem::current_path() << "\n";
  server.init_ssl("../../include/cinatra/server.crt",
                  "../../include/cinatra/server.key", "test");
  server.set_http_handler<GET, POST>(
      "/ssl", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "ssl");
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client{};
  [[maybe_unused]] auto r = client.init_ssl();

  auto result = client.get("https://127.0.0.1:19001/ssl");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "ssl");
  std::cout << "ssl ok\n";
}
#endif

TEST_CASE("test http download server") {
  cinatra::coro_http_server server(1, 9006);
  std::string filename = "test_download.txt";
  create_file(filename, 1010);

  // curl http://127.0.0.1:9006/download/test_download.txt will download
  // test_download.txt file
  server.set_transfer_chunked_size(100);
  server.set_static_res_dir("download", "");
  server.async_start();
  std::this_thread::sleep_for(200ms);

  {
    coro_http_client client{};
    auto result = async_simple::coro::syncAwait(client.async_download(
        "http://127.0.0.1:9006/download/test_download.txt", "download.txt"));

    CHECK(result.status == 200);
    std::string download_file = fs::absolute("download.txt").string();
    std::ifstream ifs(download_file, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        (std::istreambuf_iterator<char>()));
    CHECK(content.size() == 1010);
    CHECK(content[0] == 'A');
  }

  {
    coro_http_client client{};
    auto result = async_simple::coro::syncAwait(client.async_download(
        "http://127.0.0.1:9006/download/test_download.txt", "download1.txt",
        "0-"));

    CHECK(result.status == 200);
    std::string download_file = fs::absolute("download1.txt").string();
    std::ifstream ifs(download_file, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        (std::istreambuf_iterator<char>()));
    CHECK(content.size() == 1010);
    CHECK(content[0] == 'A');
  }
}

TEST_CASE("test restful api") {
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/test2/{}/test3/{}",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          // coroutine in other thread.
          CHECK(req.matches_.str(1) == "name");
          CHECK(req.matches_.str(2) == "test");
          resp.set_status_and_content(cinatra::status_type::ok, "hello world");
        });
        co_return;
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      R"(/numbers/(\d+)/test/(\d+))",
      [](coro_http_request &req, coro_http_response &response) {
        CHECK(req.matches_.str(1) == "100");
        CHECK(req.matches_.str(2) == "200");
        response.set_status_and_content(status_type::ok, "number regex ok");
      });
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/test4/{}", [](coro_http_request &req, coro_http_response &response) {
        CHECK(req.matches_.str(1) == "100");
        response.set_status_and_content(status_type::ok, "number regex ok");
      });

  server.async_start();

  coro_http_client client;
  auto result = client.get("http://127.0.0.1:19001/test2/name/test3/test");
  result = client.get("http://127.0.0.1:19001/numbers/100/test/200");
  result = client.get("http://127.0.0.1:19001/test4/100");
  CHECK(result.status == 200);
}

TEST_CASE("test response standalone") {
  coro_http_response resp(nullptr);
  resp.set_status_and_content(status_type::ok, "ok");
  CHECK(resp.content() == "ok");
  CHECK(resp.content_size() == 2);
  CHECK(resp.need_date());
  resp.need_date_head(false);
  CHECK(!resp.need_date());

  std::string str;
  resp.build_resp_str(str);
  CHECK(!str.empty());
  CHECK(str.find("200") != std::string::npos);
  resp.clear();
  str.clear();

  resp.set_status_and_content(status_type::ok, "");
  std::vector<http_header> v{{"hello", "world"}};
  resp.add_header_span(v);
  resp.build_resp_str(str);
  CHECK(str.find("200") != std::string::npos);
  CHECK(str.find("hello: world\r\n") != std::string::npos);
  resp.clear();
  str.clear();

  resp.set_keepalive(true);
  resp.build_resp_str(str);
  CHECK(str.find("501") != std::string::npos);
  CHECK(str.find("hello: world\r\n") == std::string::npos);
  resp.set_format_type(format_type::chunked);
  resp.build_resp_str(str);
  CHECK(str.find("501") != std::string::npos);
  resp.clear();
  str.clear();

  std::string_view out = "hello";
  resp.set_status_and_content_view(status_type::ok, out);
  resp.build_resp_str(str);
  CHECK(str.find("200") != std::string::npos);

  std::vector<asio::const_buffer> buffers;
  resp.set_content_type<4>();
  resp.build_resp_head(buffers);
  CHECK(buffers.size() == 9);
}

TEST_CASE("test radix tree restful api") {
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "ok");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/user/:id", [](coro_http_request &req, coro_http_response &response) {
        CHECK(req.params_["id"] == "cinatra");
        response.set_status_and_content(status_type::ok, "ok");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/user/:id/subscriptions",
      [](coro_http_request &req, coro_http_response &response) {
        CHECK(req.params_["id"] == "subid");
        response.set_status_and_content(status_type::ok, "ok");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/users/:userid/subscriptions/:subid",
      [](coro_http_request &req, coro_http_response &response) {
        CHECK(req.params_["userid"] == "ultramarines");
        CHECK(req.params_["subid"] == "guilliman");
        response.set_status_and_content(status_type::ok, "ok");
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/values/:x/:y/:z",
      [](coro_http_request &req, coro_http_response &response) {
        CHECK(req.params_["x"] == "guilliman");
        CHECK(req.params_["y"] == "cawl");
        CHECK(req.params_["z"] == "yvraine");
        response.set_status_and_content(status_type::ok, "ok");
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;
  client.get("http://127.0.0.1:19001/user/cinatra");
  client.get("http://127.0.0.1:19001/user/subid/subscriptions");
  client.get(
      "http://127.0.0.1:19001/user/ultramarines/subscriptions/guilliman");
  client.get("http://127.0.0.1:19001/value/guilliman/cawl/yvraine");

  client.post("http://127.0.0.1:19001/user/cinatra", "hello",
              req_content_type::string);
  client.post("http://127.0.0.1:19001/user/subid/subscriptions", "hello",
              req_content_type::string);
  client.post(
      "http://127.0.0.1:19001/user/ultramarines/subscriptions/guilliman",
      "hello", req_content_type::string);
  client.post("http://127.0.0.1:19001/value/guilliman/cawl/yvraine", "hello",
              req_content_type::string);
}

TEST_CASE("test coro radix tree restful api") {
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          response.set_status_and_content(status_type::ok, "ok");
        });
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/user/:id",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          CHECK(req.params_["id"] == "cinatra");
          response.set_status_and_content(status_type::ok, "ok");
        });
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/user/:id/subscriptions",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&] {
          CHECK(req.params_["id"] == "subid");
          response.set_status_and_content(status_type::ok, "ok");
        });
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/users/:userid/subscriptions/:subid",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&] {
          CHECK(req.params_["userid"] == "ultramarines");
          CHECK(req.params_["subid"] == "guilliman");
          response.set_status_and_content(status_type::ok, "ok");
        });
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/values/:x/:y/:z",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&] {
          CHECK(req.params_["x"] == "guilliman");
          CHECK(req.params_["y"] == "cawl");
          CHECK(req.params_["z"] == "yvraine");
          response.set_status_and_content(status_type::ok, "ok");
        });
      });

  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/ai/robot/:messages",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          CHECK(req.params_["messages"] == "android");
          response.set_status_and_content(status_type::ok, "ok");
        });
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;
  client.get("http://127.0.0.1:19001/user/cinatra");
  client.get("http://127.0.0.1:19001/user/subid/subscriptions");
  client.get(
      "http://127.0.0.1:19001/user/ultramarines/subscriptions/guilliman");
  client.get("http://127.0.0.1:19001/value/guilliman/cawl/yvraine");

  client.post("http://127.0.0.1:19001/user/cinatra", "hello",
              req_content_type::string);
  client.post("http://127.0.0.1:19001/user/subid/subscriptions", "hello",
              req_content_type::string);
  client.post(
      "http://127.0.0.1:19001/user/ultramarines/subscriptions/guilliman",
      "hello", req_content_type::string);
  client.post("http://127.0.0.1:19001/value/guilliman/cawl/yvraine", "hello",
              req_content_type::string);
  client.post("http://127.0.0.1:19001/ai/robot/android", "hello",
              req_content_type::string);
}

TEST_CASE("test reverse proxy") {
  SUBCASE(
      "exception tests: empty hosts, empty weights test or count not equal") {
    cinatra::coro_http_server server(1, 19002);
    CHECK_THROWS_AS(server.set_http_proxy_handler<cinatra::http_method::GET>(
                        "/", {}, coro_io::load_blance_algorithm::WRR, {2, 1}),
                    std::invalid_argument);

    CHECK_THROWS_AS(server.set_http_proxy_handler<cinatra::http_method::GET>(
                        "/", {"127.0.0.1:8801", "127.0.0.1:8802"},
                        coro_io::load_blance_algorithm::WRR),
                    std::invalid_argument);

    CHECK_THROWS_AS(server.set_http_proxy_handler<cinatra::http_method::GET>(
                        "/", {"127.0.0.1:8801", "127.0.0.1:8802"},
                        coro_io::load_blance_algorithm::WRR, {1}),
                    std::invalid_argument);

    CHECK_THROWS_AS(
        server.set_http_proxy_handler<cinatra::http_method::GET>("/", {}),
        std::invalid_argument);
  }

  cinatra::coro_http_server web_one(1, 9004);

  web_one.set_http_handler<cinatra::GET, cinatra::POST>(
      "/",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          response.set_status_and_content(status_type::ok, "web1");
        });
      });

  web_one.async_start();

  cinatra::coro_http_server web_two(1, 19002);

  web_two.set_http_handler<cinatra::GET, cinatra::POST>(
      "/",
      [](coro_http_request &req,
         coro_http_response &response) -> async_simple::coro::Lazy<void> {
        co_await coro_io::post([&]() {
          response.set_status_and_content(status_type::ok, "web2");
        });
      });

  web_two.async_start();

  cinatra::coro_http_server web_three(1, 9003);

  web_three.set_http_handler<cinatra::GET, cinatra::POST>(
      "/", [](coro_http_request &req, coro_http_response &response) {
        response.set_status_and_content(status_type::ok, "web3");
      });

  web_three.async_start();

  std::this_thread::sleep_for(200ms);

  coro_http_server proxy_wrr(2, 18090);
  proxy_wrr.set_http_proxy_handler<GET, POST>(
      "/", {"127.0.0.1:9004", "127.0.0.1:19002", "127.0.0.1:9003"},
      coro_io::load_blance_algorithm::WRR, {10, 5, 5}, log_t{}, check_t{});

  coro_http_server proxy_rr(2, 8091);
  proxy_rr.set_http_proxy_handler<GET, POST>(
      "/", {"127.0.0.1:9004", "127.0.0.1:19002", "127.0.0.1:9003"},
      coro_io::load_blance_algorithm::RR, {}, log_t{});

  coro_http_server proxy_random(2, 8092);
  proxy_random.set_http_proxy_handler<GET, POST>(
      "/", {"127.0.0.1:9004", "127.0.0.1:19002", "127.0.0.1:9003"});

  coro_http_server proxy_all(2, 8093);
  proxy_all.set_http_proxy_handler(
      "/", {"127.0.0.1:9004", "127.0.0.1:19002", "127.0.0.1:9003"});

  proxy_wrr.async_start();
  proxy_rr.async_start();
  proxy_random.async_start();
  proxy_all.async_start();

  std::this_thread::sleep_for(200ms);

  coro_http_client client_rr;
  resp_data resp_rr = client_rr.get("http://127.0.0.1:8091/");
  CHECK(resp_rr.resp_body == "web1");
  resp_rr = client_rr.get("http://127.0.0.1:8091/");
  CHECK(resp_rr.resp_body == "web2");
  resp_rr = client_rr.get("http://127.0.0.1:8091/");
  CHECK(resp_rr.resp_body == "web3");
  resp_rr = client_rr.get("http://127.0.0.1:8091/");
  CHECK(resp_rr.resp_body == "web1");
  resp_rr = client_rr.get("http://127.0.0.1:8091/");
  CHECK(resp_rr.resp_body == "web2");
  resp_rr = client_rr.post("http://127.0.0.1:8091/", "test content",
                           req_content_type::text);
  CHECK(resp_rr.resp_body == "web3");

  coro_http_client client_wrr;
  resp_data resp = client_wrr.get("http://127.0.0.1:18090/");
  CHECK(resp.resp_body == "web1");
  resp = client_wrr.get("http://127.0.0.1:18090/");
  CHECK(resp.resp_body == "web1");
  resp = client_wrr.get("http://127.0.0.1:18090/");
  CHECK(resp.resp_body == "web2");
  resp = client_wrr.get("http://127.0.0.1:18090/");
  CHECK(resp.resp_body == "web3");

  coro_http_client client_random;
  resp_data resp_random = client_random.get("http://127.0.0.1:8092/");
  std::cout << resp_random.resp_body << "\n";
  CHECK(!resp_random.resp_body.empty());

  coro_http_client client_all;
  resp_random = client_all.post("http://127.0.0.1:8093/", "test content",
                                req_content_type::text);
  std::cout << resp_random.resp_body << "\n";
  CHECK(!resp_random.resp_body.empty());
}

TEST_CASE("reverse proxy forwards headers without hashing their names") {
  std::atomic<bool> forwarded = false;
  coro_http_server upstream(1, 0);
  upstream.set_http_handler<POST>(
      "/", [&forwarded](coro_http_request &req, coro_http_response &response) {
        forwarded = req.get_header_value("X-Proxy-Test") == "forwarded" &&
                    req.get_header_value("Content-Length") == "7";
        response.set_status_and_content(status_type::ok,
                                        std::string(req.get_body()));
      });
  upstream.async_start();
  std::this_thread::sleep_for(50ms);

  std::string upstream_host = "127.0.0.1:" + std::to_string(upstream.port());
  coro_http_server proxy(1, 0);
  proxy.set_http_proxy_handler<POST>("/", {upstream_host});
  proxy.async_start();
  std::this_thread::sleep_for(50ms);

  coro_http_client client;
  client.add_header("X-Proxy-Test", "forwarded");
  auto result = client.post("http://127.0.0.1:" + std::to_string(proxy.port()),
                            "content", req_content_type::text);
  CHECK(result.status == 200);
  CHECK(result.resp_body == "content");
  CHECK(forwarded);

  proxy.stop();
  upstream.stop();
}

TEST_CASE("test reverse proxy download") {
  cinatra::coro_http_server server(1, 19001);
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/test_chunked",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        resp.set_format_type(format_type::chunked);
        bool ok;
        if (ok = co_await resp.get_conn()->begin_chunked(); !ok) {
          co_return;
        }

        std::vector<std::string> vec{"hello", " world", " ok"};

        for (auto &str : vec) {
          if (ok = co_await resp.get_conn()->write_chunked(str); !ok) {
            co_return;
          }
        }

        ok = co_await resp.get_conn()->end_chunked();
      });
  server.set_http_handler<cinatra::GET, cinatra::POST>(
      "/test", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "hello world");
      });
  server.set_http_handler<GET>(
      "/test_multipart",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        bool ok;
        if (ok = co_await resp.get_conn()->begin_multipart(); !ok) {
          co_return;
        }

        std::vector<std::string> vec{"hello", " world", " multipart"};

        for (auto &str : vec) {
          if (ok = co_await resp.get_conn()->write_multipart(str, "text/plain");
              !ok) {
            co_return;
          }
        }

        ok = co_await resp.get_conn()->end_multipart();
      });
  server.async_start();

  coro_http_server proxy_rr(2, 8001);
  proxy_rr.set_http_proxy_handler<GET, POST>(
      "/([^]+)", {"127.0.0.1:19001"}, coro_io::load_blance_algorithm::RR);
  proxy_rr.async_start();

  coro_http_client client{};
  auto result = client.get("http://127.0.0.1:8001/test");
  CHECK(result.resp_body == "hello world");

  result = client.get("http://127.0.0.1:8001/test_chunked");
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world ok");

  coro_http_client client1{};
  result = client1.get("http://127.0.0.1:8001/test_multipart");
  std::cout << result.net_err.message() << std::endl;
  CHECK(result.status == 200);
  CHECK(result.resp_body == "hello world multipart");
}

TEST_CASE("test reverse proxy websocket") {
  {
    coro_http_server proxy_server(1, 9005);
    CHECK_THROWS_AS(proxy_server.set_websocket_proxy_handler("/ws_echo", {}),
                    std::invalid_argument);
  }
  coro_http_server server(1, 9005);
  server.set_http_handler<cinatra::GET>(
      "/ws_echo",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        CHECK(req.get_content_type() == content_type::websocket);
        websocket_result result{};
        while (true) {
          result = co_await req.get_conn()->read_websocket();
          if (result.ec) {
            break;
          }

          auto ec = co_await req.get_conn()->write_websocket(result.data);
          if (ec) {
            break;
          }
        }
      });
  server.async_start();

  coro_http_server proxy_server(1, 19002);
  proxy_server.set_websocket_proxy_handler("/ws_echo",
                                           {"ws://127.0.0.1:9005/ws_echo"});
  proxy_server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client{};
  auto r = async_simple::coro::syncAwait(
      client.connect("ws://127.0.0.1:19002/ws_echo"));
  CHECK(!r.net_err);
  for (int i = 0; i < 10; i++) {
    async_simple::coro::syncAwait(client.write_websocket("test websocket"));
    auto data = async_simple::coro::syncAwait(client.read_websocket());
    std::cout << data.resp_body << "\n";
    CHECK(data.resp_body == "test websocket");
  }
}

TEST_CASE("test static res dir dynamic file detection") {
  namespace fs = std::filesystem;

  // Prepare temp directory with initial files
  fs::path dir = "test_static_www";
  fs::path subdir = dir / "css";
  fs::remove_all(dir);
  fs::create_directories(subdir);

  auto write_file = [](const fs::path &p, std::string_view content) {
    std::ofstream f(p);
    f << content;
  };
  write_file(dir / "index.html", "<h1>hello</h1>");
  write_file(subdir / "style.css", "body{}");

  coro_http_server server(1, 19001);

  // Normal API route registered before static dir - must not be intercepted
  server.set_http_handler<GET>(
      "/api/hello", [](coro_http_request &, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "api ok");
      });

  // uri_suffix empty: files are served at root /(.+), base dir is
  // "test_static_www"
  server.set_static_res_dir("", dir.string());

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;

  // Existing files are accessible at root path
  auto res = client.get("http://127.0.0.1:19001/index.html");
  CHECK(res.status == 200);
  res = client.get("http://127.0.0.1:19001/css/style.css");
  CHECK(res.status == 200);

  // Normal API route is not intercepted by the static handler
  res = client.get("http://127.0.0.1:19001/api/hello");
  CHECK(res.status == 200);
  CHECK(res.resp_body == "api ok");

  // New file added after startup is immediately accessible (dynamic detection)
  write_file(dir / "new.html", "<p>new file</p>");
  res = client.get("http://127.0.0.1:19001/new.html");
  CHECK(res.status == 200);

  // Directory traversal is rejected: path escapes static_dir_ → 400
  res = client.get("http://127.0.0.1:19001/sub/../../etc/passwd");
  CHECK(res.status != 200);

  // Manual cache populate: new.html enters cache
  server.set_max_size_of_cache_files();
  res = client.get("http://127.0.0.1:19001/new.html");
  CHECK(res.status == 200);

  // Auto refresh: add a file, wait for the refresh timer to fire and update
  // cache
  server.set_cache_refresh_interval(std::chrono::milliseconds(200));
  write_file(dir / "auto_cached.html", "<p>auto</p>");
  std::this_thread::sleep_for(500ms);  // wait for at least one refresh cycle
  res = client.get("http://127.0.0.1:19001/auto_cached.html");
  CHECK(res.status == 200);

  server.stop();
  fs::remove_all(dir);
}

TEST_CASE("test static res dir with uri suffix") {
  namespace fs = std::filesystem;

  fs::path dir = "test_static_assets";
  fs::remove_all(dir);
  fs::create_directories(dir);

  std::ofstream(dir / "hello.txt") << "hello world";

  coro_http_server server(1, 19001);
  // uri_suffix "assets": URI prefix is /assets/
  server.set_static_res_dir("assets", dir.string());

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;
  auto res = client.get("http://127.0.0.1:19001/assets/hello.txt");
  CHECK(res.status == 200);

  // New file added after startup
  std::ofstream(dir / "added.txt") << "added";
  res = client.get("http://127.0.0.1:19001/assets/added.txt");
  CHECK(res.status == 200);

  server.stop();
  fs::remove_all(dir);
}

TEST_CASE("test error handler") {
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::GET>(
      "/throw_ex", [](coro_http_request &req, coro_http_response &resp) {
        throw std::runtime_error("something went wrong");
      });
  server.set_http_handler<cinatra::GET>(
      "/coro_throw_ex",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        throw std::runtime_error("coro went wrong");
        co_return;
      });

  server.set_error_handler([](coro_http_request &req, coro_http_response &resp,
                              std::string_view what) {
    resp.set_status(status_type::internal_server_error);
    resp.add_header("Content-Type", "application/json");
    resp.set_content(std::string("{\"error\":\"") + std::string(what) + "\"}");
  });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;
  auto result = client.get("http://127.0.0.1:19001/throw_ex");
  CHECK(result.status == 500);
  CHECK(result.resp_body.find("something went wrong") != std::string::npos);

  result = client.get("http://127.0.0.1:19001/coro_throw_ex");
  CHECK(result.status == 500);
  CHECK(result.resp_body.find("coro went wrong") != std::string::npos);

  server.stop();
}

TEST_CASE("test static res dir content-disposition") {
  namespace fs = std::filesystem;

  fs::path dir = "test_static_cd";
  fs::remove_all(dir);
  fs::create_directories(dir);

  std::ofstream(dir / "index.html") << "<h1>hello</h1>";
  std::ofstream(dir / "style.css") << "body{}";
  std::ofstream(dir / "app.js") << "console.log(1)";
  std::ofstream(dir / "logo.png") << "PNG";
  std::ofstream(dir / "data.bin") << "\x00\x01\x02";

  coro_http_server server(1, 19001);
  server.set_static_res_dir("", dir.string());
  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client2;
  auto check = [&](std::string_view path, bool expect_inline) {
    auto r =
        client2.get(std::string("http://127.0.0.1:19001/") + std::string(path));
    CHECK(r.status == 200);
    std::string cd;
    for (auto &h : r.resp_headers) {
      if (h.name == "Content-Disposition" || h.name == "content-disposition") {
        cd = std::string(h.value);
        break;
      }
    }
    if (expect_inline) {
      CHECK(cd == "inline");
    }
    else {
      CHECK(cd.find("attachment") != std::string::npos);
    }
  };

  check("index.html", true);
  check("style.css", true);
  check("app.js", true);
  check("logo.png", true);
  check("data.bin", false);

  server.stop();
  fs::remove_all(dir);
}

// Regression test: handle_read must not pass nullptr to memcpy when
// part_size == 0 (i.e. response headers arrived but no body bytes buffered).
TEST_CASE("test client handle_read no body bytes buffered") {
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::GET>(
      "/empty_body", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "");
      });
  server.set_http_handler<cinatra::GET>(
      "/small_body", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "hello");
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  coro_http_client client;
  auto r = client.get("http://127.0.0.1:19001/empty_body");
  CHECK(r.status == 200);
  CHECK(r.resp_body.empty());

  r = client.get("http://127.0.0.1:19001/small_body");
  CHECK(r.status == 200);
  CHECK(r.resp_body == "hello");

  server.stop();
}

TEST_CASE("test multipart early return keeps server valid") {
  // Verify that when a multipart handler returns early (e.g. 503) without
  // reading the body, the server properly closes that connection and continues
  // serving subsequent requests from other clients without parse errors.
  cinatra::coro_http_server server(1, 19001);

  server.set_http_handler<cinatra::POST>(
      "/upload",
      [](coro_http_request &req,
         coro_http_response &resp) -> async_simple::coro::Lazy<void> {
        // Simulate rate-limit: return 503 without reading multipart body
        resp.set_status_and_content(status_type::service_unavailable,
                                    "too many requests");
        co_return;
      });

  server.set_http_handler<cinatra::GET>(
      "/ping", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "pong");
      });

  server.async_start();
  std::this_thread::sleep_for(200ms);

  // Client 1: upload multipart, server returns 503 early (body not read)
  {
    coro_http_client client{};
    client.add_str_part("field", std::string(1024, 'x'));
    auto r = async_simple::coro::syncAwait(
        client.async_upload_multipart("http://127.0.0.1:19001/upload"));
    // Server may have sent 503 and closed before client finished writing.
    // Depending on TCP timing, client may see 503 or a write/connection error.
    CHECK((r.status == 503 || r.net_err));
  }

  // Client 2: new connection, server must still be healthy (no parse errors)
  {
    coro_http_client client{};
    auto r = client.get("http://127.0.0.1:19001/ping");
    CHECK(r.status == 200);
    CHECK(r.resp_body == "pong");
  }

  server.stop();
}

TEST_CASE("test max http header size") {
  cinatra::coro_http_server server(1, 19001);
  server.set_max_http_header_size(256);  // very small limit for testing
  server.set_http_handler<cinatra::GET>(
      "/ok", [](coro_http_request &req, coro_http_response &resp) {
        resp.set_status_and_content(status_type::ok, "ok");
      });
  server.async_start();
  std::this_thread::sleep_for(200ms);

  // Normal request: small header, should succeed
  coro_http_client client;
  auto r = client.get("http://127.0.0.1:19001/ok");
  CHECK(r.status == 200);

  // Oversized header: add a huge custom header to exceed the 256-byte limit
  coro_http_client client2;
  client2.add_header("X-Padding", std::string(512, 'A'));
  r = client2.get("http://127.0.0.1:19001/ok");
  CHECK(r.status == 431);

  server.stop();
}
