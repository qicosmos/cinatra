#define DOCTEST_CONFIG_IMPLEMENT

#include <array>
#include <cstdint>
#include <future>
#include <map>

#include "cinatra/coro_http_server.hpp"
#include "cinatra/http_header_matcher.hpp"
#include "cinatra/secure_string_hash.hpp"
#include "doctest/doctest.h"

using namespace cinatra;

std::string_view REQ =
    "R(GET /wp-content/uploads/2010/03/hello-kitty-darth-vader-pink.jpg "
    "HTTP/1.1\r\n"
    "Host: www.kittyhell.com\r\n"
    "User-Agent: Mozilla/5.0 (Macintosh; U; Intel Mac OS X 10.6; ja-JP-mac; "
    "rv:1.9.2.3) Gecko/20100401 Firefox/3.6.3 "
    "Pathtraq/0.9\r\n"
    "Accept: "
    "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
    "Accept-Language: ja,en-us;q=0.7,en;q=0.3\r\n"
    "Accept-Encoding: gzip,deflate\r\n"
    "Accept-Charset: Shift_JIS,utf-8;q=0.7,*;q=0.7\r\n"
    "Keep-Alive: 115\r\n"
    "Connection: keep-alive\r\n"
    "Cookie: wp_ozh_wsa_visits=2; wp_ozh_wsa_visit_lasttime=xxxxxxxxxx; "
    "__utma=xxxxxxxxx.xxxxxxxxxx.xxxxxxxxxx.xxxxxxxxxx.xxxxxxxxxx.x; "
    "__utmz=xxxxxxxxx.xxxxxxxxxx.x.x.utmccn=(referral)|utmcsr=reader.livedoor."
    "com|utmcct=/reader/|utmcmd=referral\r\n"
    "\r\n)";

std::string_view multipart_str =
    "R(POST / HTTP/1.1\r\n"
    "User-Agent: PostmanRuntime/7.39.0\r\n"
    "Accept: */*\r\n"
    "Cache-Control: no-cache\r\n"
    "Postman-Token: 33c25732-1648-42ed-a467-cc9f1eb1e961\r\n"
    "Host: purecpp.cn\r\n"
    "Accept-Encoding: gzip, deflate, br\r\n"
    "Connection: keep-alive\r\n"
    "Content-Type: multipart/form-data; "
    "boundary=--------------------------559980232503017651158362\r\n"
    "Cookie: CSESSIONID=87343c8a24f34e28be05efea55315aab\r\n"
    "\r\n"
    "----------------------------559980232503017651158362\r\n"
    "Content-Disposition: form-data; name=\"test\"\r\n"
    "tom\r\n"
    "----------------------------559980232503017651158362--\r\n";

std::string_view bad_multipart_str =
    "R(POST / HTTP/1.1\r\n"
    "User-Agent: PostmanRuntime/7.39.0\r\n"
    "Accept: */*\r\n"
    "Cache-Control: no-cache\r\n"
    "Postman-Token: 33c25732-1648-42ed-a467-cc9f1eb1e961\r\n"
    "Host: purecpp.cn\r\n"
    "Accept-Encoding: gzip, deflate, br\r\n"
    "Connection: keep-alive\r\n"
    "Content-Type: multipart/form-data; boundary=559980232503017651158362\r\n"
    "Cookie: CSESSIONID=87343c8a24f34e28be05efea55315aab\r\n"
    "\r\n"
    "559980232503017651158362\r\n"
    "Content-Disposition: form-data; name=\"test\"\r\n"
    "tom\r\n"
    "559980232503017651158362--\r\n";

std::string_view resp_str =
    "R(HTTP/1.1 400 Bad Request\r\n"
    "Connection: keep-alive\r\n"
    "Content-Length: 20\r\n"
    "Host: cinatra\r\n"
    "\r\n\r\n"
    "the url is not right)";

TEST_CASE("http_parser test") {
  http_parser parser{};
  parser.parse_request(REQ.data(), REQ.size(), 0);
  CHECK(parser.body_len() == 0);
  CHECK(parser.body_len() + parser.header_len() == parser.total_len());
  CHECK(parser.has_connection());

  parser = {};
  std::string_view str(REQ.data(), 20);
  int ret = parser.parse_request(str.data(), str.size(), 0);
  CHECK(ret < 0);

  parser = {};
  ret = parser.parse_request(multipart_str.data(), multipart_str.size(), 0);
  CHECK(ret > 0);
  auto boundary = parser.get_boundary();
  CHECK(boundary == "--------------------------559980232503017651158362");

  parser = {};
  ret = parser.parse_request(bad_multipart_str.data(), bad_multipart_str.size(),
                             0);
  CHECK(ret > 0);
  auto bad_boundary = parser.get_boundary();
  CHECK(bad_boundary.empty());

  parser = {};
  std::string_view part_resp(resp_str.data(), 20);
  ret = parser.parse_response(part_resp.data(), part_resp.size(), 0);
  CHECK(ret < 0);
}

std::string_view req_str =
    "R(GET /wp-content/uploads/2010/03/hello-kitty-darth-vader-pink.jpg "
    "HTTP/1.1\r\n"
    "Content-Type: application/octet-stream"
    "Host: cinatra\r\n"
    "\r\n)";

std::string_view req_str1 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: cinatra\r\n"
    "\r\n)";

std::string_view req_str2 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: websocket\r\n"
    "\r\n)";

std::string_view req_str3 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: websocket\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Extensions: permessage-deflate\r\n"
    "\r\n)";

std::string_view req_str4 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: websocket\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Content-Encoding: gzip\r\n"
    "\r\n)";

std::string_view req_str5 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: websocket\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Content-Encoding: deflate\r\n"
    "\r\n)";

std::string_view req_str6 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: websocket\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Content-Encoding: br\r\n"
    "\r\n)";

std::string_view req_str7 =
    "R(GET /ws "
    "HTTP/1.1\r\n"
    "Connection: upgrade\r\n"
    "Upgrade: websocket\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Content-Encoding: cinatra\r\n"
    "\r\n)";

TEST_CASE("http_request test") {
  http_parser parser{};
  int ret = parser.parse_request(req_str.data(), req_str.size(), 0);
  CHECK(ret);
  coro_http_request req(parser, nullptr);
  CHECK(parser.msg().empty());

  CHECK(req.get_accept_encoding().empty());
  CHECK(req.get_content_type() == content_type::octet_stream);
  CHECK(req.get_boundary().empty());

  req.set_aspect_data(std::string("test"));
  CHECK(req.get_aspect_data().size() == 1);
  req.set_aspect_data(std::vector<std::string>{"test", "aspect"});
  CHECK(req.get_aspect_data().size() == 2);
  CHECK(!req.is_support_compressed());
  CHECK(!req.is_upgrade());

  parser = {};
  parser.parse_request(req_str2.data(), req_str2.size(), 0);
  CHECK(!req.is_upgrade());

  parser = {};
  parser.parse_request(req_str3.data(), req_str3.size(), 0);
  CHECK(req.is_upgrade());
  CHECK(req.is_support_compressed());
  CHECK(req.get_encoding_type() == content_encoding::none);

  parser = {};
  parser.parse_request(req_str4.data(), req_str4.size(), 0);
  CHECK(req.is_upgrade());
  CHECK(req.get_encoding_type() == content_encoding::gzip);

  parser = {};
  parser.parse_request(req_str5.data(), req_str5.size(), 0);
  CHECK(req.is_upgrade());
  CHECK(req.get_encoding_type() == content_encoding::deflate);

  parser = {};
  parser.parse_request(req_str6.data(), req_str6.size(), 0);
  CHECK(req.is_upgrade());
  CHECK(req.get_encoding_type() == content_encoding::br);

  parser = {};
  parser.parse_request(req_str7.data(), req_str7.size(), 0);
  CHECK(req.is_upgrade());
  CHECK(req.get_encoding_type() == content_encoding::none);
}

TEST_CASE("Accept-Encoding quality uses explicit weights before wildcard") {
  CHECK(accept_encoding_quality("", "gzip") == 0);
  CHECK(accept_encoding_quality("x-gzip", "gzip") == 0);
  CHECK(accept_encoding_quality("gzip", "gzip") == 1);
  CHECK(accept_encoding_quality("*;q=1, gzip;q=0", "gzip") == 0);
  CHECK(accept_encoding_quality("gzip;q=0, *;q=1", "gzip") == 0);
  CHECK(accept_encoding_quality("gzip;q=0, *;q=0.125", "br") == 0.125);
  CHECK(accept_encoding_quality("gzip;q=1.000", "gzip") == 1);
  const auto weighted = "\tBr ;\tQ=0.4\t, gzip;q=0.800";
  CHECK(accept_encoding_quality(weighted, "br") == 0.4);
  CHECK(accept_encoding_quality(weighted, "gzip") == 0.8);

  for (const auto header : {"gzip;q=", "gzip;q=nan", "gzip;q=1.001",
                            "gzip;q=0.1234", "gzip;q=0.1e0"}) {
    CHECK(accept_encoding_quality(header, "gzip") == 0);
  }
}

TEST_CASE("request content type follows header order and chunked precedence") {
  http_parser parser{};
  coro_http_request request(parser, nullptr);
  auto parse_headers = [&](std::string_view headers) {
    REQUIRE(parser.parse_request(headers.data(), headers.size(), 0) > 0);
    return request.get_content_type();
  };

  CHECK(parse_headers("POST / HTTP/1.1\r\n"
                      "cOnTeNt-TyPe: application/x-www-form-urlencoded\r\n"
                      "tRaNsFeR-EnCoDiNg: chunked\r\n\r\n") ==
        content_type::chunked);
  CHECK(parse_headers("POST / HTTP/1.1\r\n"
                      "Transfer-Encoding: identity\r\n"
                      "Content-Type: application/octet-stream\r\n"
                      "Transfer-Encoding: chunked\r\n\r\n") ==
        content_type::octet_stream);
  CHECK(parse_headers("POST / HTTP/1.1\r\n"
                      "Content-Type:\r\n"
                      "content-type: multipart/form-data\r\n\r\n") ==
        content_type::unknown);
}

TEST_CASE("header storage grows without changing order or the field limit") {
  http_parser parser;
  const size_t limit = CINATRA_MAX_HTTP_HEADER_FIELD_SIZE;
  for (size_t n : {size_t{4}, size_t{5}, limit, limit + 1, size_t{1}}) {
    CAPTURE(n);
    std::string input = "GET /p?v=3 HTTP/1.1\r\n";
    for (size_t i = 0; i < n; ++i) {
      input += "X-" + std::to_string(i) + ": value\r\n";
    }
    input += "\r\n";
    int rc = parser.parse_request(input.data(), input.size(), 0);
    if (n > limit) {
      CHECK(rc < 0);
      continue;
    }
    REQUIRE(rc == static_cast<int>(input.size()));
    REQUIRE(parser.get_headers().size() == n);
    CHECK(parser.get_query_value("v") == "3");
    CHECK(parser.get_headers().back().name == "X-" + std::to_string(n - 1));
    CHECK(parser.get_header_value("x-0") == "value");
  }

  http_parser response;
  constexpr std::string_view data =
      "HTTP/1.1 200 OK\r\nA: 1\r\nB: 2\r\nC: 3\r\nD: 4\r\nContent-Length: "
      "12\r\n\r\n";
  if (limit >= 5) {
    REQUIRE(response.parse_response(data.data(), data.size(), 0) > 0);
    CHECK(response.body_len() == 12);
    CHECK(response.get_headers().size() == 5);
  }
}

TEST_CASE("a query map reference follows appended form fields") {
  http_parser parser;
  const auto &map = parser.queries();
  CHECK(map.empty());
  parser.parse_query("a=one&b=two");
  REQUIRE(map.size() == 2);
  CHECK(map.at("b") == "two");
}

TEST_CASE(
    "small queries preserve first values across indexing and form fields") {
  http_parser parser;
  coro_http_request request(parser, nullptr);
  auto read = [&](std::string_view input) {
    REQUIRE(parser.parse_request(input.data(), input.size(), 0) > 0);
  };
  auto fields = [&] {
    std::map<std::string_view, std::string_view> result;
    request.for_each_query([&](auto name, auto value) {
      CHECK(result.emplace(name, value).second);
    });
    return result;
  };
  read("POST /?a=one&b=&a=two&&=ignored HTTP/1.1\r\nHost: local\r\n\r\n");
  REQUIRE(fields().size() == 2);
  CHECK(request.get_query_value("a") == "one");
  CHECK(fields().at("b").empty());
  CHECK(request.get_query_value("unknown").empty());

  SUBCASE("append after reading the map") {
    const auto &map = request.get_queries();
    CHECK(map.size() == 2);
    parser.parse_query("a=three&c=4");
    REQUIRE(map.size() == 3);
    CHECK(map.at("a") == "one");
    CHECK(map.at("c") == "4");
  }
  SUBCASE("grow directly") {
    parser.parse_query("b=new&c=4&d=5");
    CHECK(fields().at("b").empty());
    CHECK(fields().at("c") == "4");
    CHECK(request.get_queries().at("d") == "5");
  }
  SUBCASE("concurrent read-only access") {
    std::promise<void> release;
    auto go = release.get_future().share();
    auto check = [&] {
      go.wait();
      const auto &map = request.get_queries();
      return map.size() == 2 && map.at("a") == "one";
    };
    auto a = std::async(std::launch::async, check);
    auto b = std::async(std::launch::async, check);
    release.set_value();
    CHECK(a.get());
    CHECK(b.get());
    auto copy = parser;
    CHECK(copy.queries().at("a") == "one");
  }
  read("GET /?key=last HTTP/1.1\r\n\r\n");
  REQUIRE(fields().size() == 1);
  CHECK(fields().at("key") == "last");
  read("GET / HTTP/1.1\r\n\r\n");
  CHECK(fields().empty());
  CHECK(request.get_queries().empty());
}

TEST_CASE("query and form fields are bounded") {
  auto make_fields = [](size_t count, bool unique) {
    std::string fields;
    for (size_t i = 0; i < count; ++i) {
      if (!fields.empty()) {
        fields.push_back('&');
      }
      if (unique) {
        fields.append("key").append(std::to_string(i));
      }
      else {
        fields.push_back('a');
      }
    }
    return fields;
  };

  http_parser parser{};
  parser.parse_query(make_fields(CINATRA_MAX_QUERY_FIELD_COUNT + 1, true));
  CHECK(parser.parameter_limit_exceeded());
  CHECK(parser.queries().size() == CINATRA_MAX_QUERY_FIELD_COUNT);

  auto over_limit = make_fields(CINATRA_MAX_QUERY_FIELD_COUNT + 1, false);
  std::string request =
      "GET /?" + over_limit + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
  http_parser request_parser{};
  CHECK(request_parser.parse_request(request.data(), request.size(), 0) < 0);
  CHECK(request_parser.parameter_limit_exceeded());

  std::string form_request =
      "POST /?url=value HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Type: application/x-www-form-urlencoded\r\n"
      "Content-Length: 0\r\n\r\n";
  http_parser form_parser{};
  REQUIRE(form_parser.parse_request(form_request.data(), form_request.size(),
                                    0) > 0);
  coro_http_request form(form_parser, nullptr);
  auto fields = make_fields(CINATRA_MAX_QUERY_FIELD_COUNT, false);
  form.set_body(fields);
  CHECK(form_parser.parameter_limit_exceeded());
}

TEST_CASE("cookie fields are bounded") {
  std::string cookies;
  for (size_t i = 0; i < CINATRA_MAX_COOKIE_COUNT; ++i) {
    if (!cookies.empty()) {
      cookies.append("; ");
    }
    cookies.append("cookie").append(std::to_string(i)).append("=value");
  }

  bool limit_exceeded = true;
  auto at_limit = get_cookies_map(cookies, &limit_exceeded);
  CHECK_FALSE(limit_exceeded);
  CHECK(at_limit.size() == CINATRA_MAX_COOKIE_COUNT);

  cookies.append("; overflow=value");
  CHECK(get_cookies_map(cookies, &limit_exceeded).empty());
  CHECK(limit_exceeded);

  std::string raw_request = "GET / HTTP/1.1\r\nCookie: " + cookies + "\r\n\r\n";
  http_parser parser;
  REQUIRE(parser.parse_request(raw_request.data(), raw_request.size(), 0) > 0);
  coro_http_request request(parser, nullptr);
  CHECK(request.get_session() == nullptr);

  auto ordinary = get_cookies_map("first=one; second=two");
  CHECK(ordinary.size() == 2);
  CHECK(ordinary.at("first") == "one");
  CHECK(ordinary.at("second") == "two");
}

TEST_CASE("client supplied session ids cannot create sessions") {
  auto &manager = session_manager::get();
  const std::string client_session_id = "client-chosen-session-id";
  REQUIRE_FALSE(manager.check_session_existence(client_session_id));

  std::string raw_request = "GET / HTTP/1.1\r\nCookie: " + CSESSIONID + "=" +
                            client_session_id + "\r\n\r\n";
  http_parser parser;
  REQUIRE(parser.parse_request(raw_request.data(), raw_request.size(), 0) > 0);
  coro_http_request request(parser, nullptr);

  CHECK(manager.get_session(client_session_id) == nullptr);
  CHECK(request.get_session(false) == nullptr);
  CHECK_FALSE(manager.check_session_existence(client_session_id));

  auto created_session = request.get_session();
  REQUIRE(created_session != nullptr);
  std::string generated_session_id = created_session->get_session_id();
  CHECK(generated_session_id != client_session_id);
  CHECK(generated_session_id.size() == 32);
  CHECK(generated_session_id.find_first_not_of("0123456789abcdef") ==
        std::string::npos);
  CHECK_FALSE(manager.check_session_existence(client_session_id));
  CHECK(manager.find_session(generated_session_id) == created_session);
  CHECK(manager.get_session(generated_session_id) == created_session);
  CHECK(request.get_session() == created_session);

  std::string existing_request = "GET / HTTP/1.1\r\nCookie: " + CSESSIONID +
                                 "=" + generated_session_id + "\r\n\r\n";
  http_parser existing_parser;
  REQUIRE(existing_parser.parse_request(existing_request.data(),
                                        existing_request.size(), 0) > 0);
  coro_http_request existing(existing_parser, nullptr);
  CHECK(existing.get_session(false) == created_session);

  std::string oversized_session_id(CINATRA_MAX_SESSION_ID_SIZE + 1, 'a');
  std::string oversized_request = "GET / HTTP/1.1\r\nCookie: " + CSESSIONID +
                                  "=" + oversized_session_id + "\r\n\r\n";
  http_parser oversized_parser;
  REQUIRE(oversized_parser.parse_request(oversized_request.data(),
                                         oversized_request.size(), 0) > 0);
  coro_http_request oversized(oversized_parser, nullptr);
  CHECK(oversized.get_session(false) == nullptr);
  CHECK_FALSE(manager.check_session_existence(oversized_session_id));

  auto replacement_session = oversized.get_session();
  REQUIRE(replacement_session != nullptr);
  CHECK(replacement_session->get_session_id() != oversized_session_id);

  created_session->invalidate();
  replacement_session->invalidate();
  manager.remove_expire_session();
  CHECK_FALSE(manager.check_session_existence(generated_session_id));
}

TEST_CASE("http header matcher handles delimiters and split reads") {
  struct {
    std::string_view input;
    size_t offset;
    bool matched;
  } cases[] = {
      {"", 0, false},
      {"plain", 5, false},
      {"header\r", 6, false},
      {"header\r\n", 6, false},
      {"header\r\n\r", 6, false},
      {"header\r\n\r\nbody", 10, true},
      {"\r\r\n\r\nnext", 5, true},
      {"\r\nx\r", 3, false},
      {"\r\n\rx", 4, false},
      {"\r\n\r\n\r\n", 4, true},
      {std::string_view{"a\0\r\n\r\nbody", 10}, 6, true},
  };
  detail::http_header_matcher matcher;
  for (const auto &test : cases) {
    auto buffer = asio::buffer(test.input);
    auto begin = asio::buffers_begin(buffer);
    auto [next, matched] = matcher(begin, asio::buffers_end(buffer));
    CHECK(matched == test.matched);
    CHECK(static_cast<size_t>(next - begin) == test.offset);
  }

  constexpr std::string_view input = "GET / HTTP/1.1\r\nHost: x\r\n\r\nbody";
  const size_t header_size = input.find("\r\n\r\n") + 4;
  for (size_t split = header_size - 3; split < header_size; ++split) {
    auto partial = asio::buffer(input.substr(0, split));
    auto begin = asio::buffers_begin(partial);
    auto [resume, matched] = matcher(begin, asio::buffers_end(partial));
    REQUIRE_FALSE(matched);
    auto complete = asio::buffer(input);
    auto full_begin = asio::buffers_begin(complete);
    auto [next, found] =
        matcher(full_begin + (resume - begin), asio::buffers_end(complete));
    CHECK(found);
    CHECK(static_cast<size_t>(next - full_begin) == header_size);
  }
}

TEST_CASE("siphash matches the reference vectors") {
  constexpr uint64_t key0 = UINT64_C(0x0706050403020100);
  constexpr uint64_t key1 = UINT64_C(0x0f0e0d0c0b0a0908);
  constexpr std::array<uint64_t, 64> expected = {
      UINT64_C(0x726fdb47dd0e0e31), UINT64_C(0x74f839c593dc67fd),
      UINT64_C(0x0d6c8009d9a94f5a), UINT64_C(0x85676696d7fb7e2d),
      UINT64_C(0xcf2794e0277187b7), UINT64_C(0x18765564cd99a68d),
      UINT64_C(0xcbc9466e58fee3ce), UINT64_C(0xab0200f58b01d137),
      UINT64_C(0x93f5f5799a932462), UINT64_C(0x9e0082df0ba9e4b0),
      UINT64_C(0x7a5dbbc594ddb9f3), UINT64_C(0xf4b32f46226bada7),
      UINT64_C(0x751e8fbc860ee5fb), UINT64_C(0x14ea5627c0843d90),
      UINT64_C(0xf723ca908e7af2ee), UINT64_C(0xa129ca6149be45e5),
      UINT64_C(0x3f2acc7f57c29bdb), UINT64_C(0x699ae9f52cbe4794),
      UINT64_C(0x4bc1b3f0968dd39c), UINT64_C(0xbb6dc91da77961bd),
      UINT64_C(0xbed65cf21aa2ee98), UINT64_C(0xd0f2cbb02e3b67c7),
      UINT64_C(0x93536795e3a33e88), UINT64_C(0xa80c038ccd5ccec8),
      UINT64_C(0xb8ad50c6f649af94), UINT64_C(0xbce192de8a85b8ea),
      UINT64_C(0x17d835b85bbb15f3), UINT64_C(0x2f2e6163076bcfad),
      UINT64_C(0xde4daaaca71dc9a5), UINT64_C(0xa6a2506687956571),
      UINT64_C(0xad87a3535c49ef28), UINT64_C(0x32d892fad841c342),
      UINT64_C(0x7127512f72f27cce), UINT64_C(0xa7f32346f95978e3),
      UINT64_C(0x12e0b01abb051238), UINT64_C(0x15e034d40fa197ae),
      UINT64_C(0x314dffbe0815a3b4), UINT64_C(0x027990f029623981),
      UINT64_C(0xcadcd4e59ef40c4d), UINT64_C(0x9abfd8766a33735c),
      UINT64_C(0x0e3ea96b5304a7d0), UINT64_C(0xad0c42d6fc585992),
      UINT64_C(0x187306c89bc215a9), UINT64_C(0xd4a60abcf3792b95),
      UINT64_C(0xf935451de4f21df2), UINT64_C(0xa9538f0419755787),
      UINT64_C(0xdb9acddff56ca510), UINT64_C(0xd06c98cd5c0975eb),
      UINT64_C(0xe612a3cb9ecba951), UINT64_C(0xc766e62cfcadaf96),
      UINT64_C(0xee64435a9752fe72), UINT64_C(0xa192d576b245165a),
      UINT64_C(0x0a8787bf8ecb74b2), UINT64_C(0x81b3e73d20b49b6f),
      UINT64_C(0x7fa8220ba3b2ecea), UINT64_C(0x245731c13ca42499),
      UINT64_C(0xb78dbfaf3a8d83bd), UINT64_C(0xea1ad565322a1a0b),
      UINT64_C(0x60e61c23a3795013), UINT64_C(0x6606d7e446282b93),
      UINT64_C(0x6ca4ecb15c5f91e1), UINT64_C(0x9f626da15c9625f3),
      UINT64_C(0xe51b38608ef25f57), UINT64_C(0x958a324ceb064572)};

  std::string input;
  for (size_t i = 0; i < expected.size(); ++i) {
    CHECK(cinatra::detail::sip_hash_2_4(input, key0, key1) == expected[i]);
    input.push_back(static_cast<char>(i));
  }
}

TEST_CASE("url decode handles hex case and invalid escape bytes") {
  using code_utils::get_string_by_urldecode;
  using code_utils::url_decode;
  using code_utils::url_encode;

  CHECK(url_decode("%aF%Fa%0f%F0") == std::string("\xAF\xFA\x0F\xF0", 4));
  CHECK(url_decode("%c0") == std::string("\xC0"));
  CHECK(url_decode("%D6%D0%CE%C4") == std::string("\xD6\xD0\xCE\xC4", 4));
  CHECK(url_decode("").empty());
  CHECK(url_decode("%") == "?");
  CHECK(url_decode("%0") == "?");
  CHECK(url_decode("ok%0Gtail") == "ok?");
  CHECK(url_decode("a+b%2Bc") == "a b+c");

  constexpr std::string_view digits = "0123456789abcdefABCDEF";
  for (int value = 0; value < 256; ++value) {
    const std::string byte(1, static_cast<char>(value));
    const auto encoded = url_encode(byte);
    CHECK(url_decode(encoded) == byte);
    CHECK(get_string_by_urldecode(encoded) == byte);
    if (digits.find(byte[0]) == std::string_view::npos) {
      // Include NUL and high-bit bytes in both hex-digit positions.
      CHECK(url_decode("%" + byte + "0") == "?");
      CHECK(url_decode("%0" + byte) == "?");
    }
  }
}

TEST_CASE("uri test") {
  std::string uri = "https://example.com?name=tom";
  uri_t u;
  bool r = u.parse_from(uri.data());
  CHECK(r);
  CHECK(u.get_port() == "443");
  context c{u, http_method::GET};
  context c1{u, http_method::GET, "test"};
  CHECK(u.get_query() == "name=tom");

  uri = "https://example.com:521?name=tom";
  r = u.parse_from(uri.data());
  CHECK(r);
  CHECK(u.get_port() == "521");

  uri = "#https://example.com?name=tom";
  r = u.parse_from(uri.data());
  CHECK(!r);

  uri = "https##://example.com?name=tom";
  r = u.parse_from(uri.data());
  CHECK(!r);

  uri = "https://^example.com?name=tom";
  r = u.parse_from(uri.data());
  CHECK(!r);

  uri = "https://example.com?^name=tom";
  r = u.parse_from(uri.data());
  CHECK(!r);

  uri = "http://username:password@example.com";
  r = u.parse_from(uri.data());
  CHECK(r);
  CHECK(u.uinfo == "username:password");

  uri = "http://example.com/data.csv#row=4";
  r = u.parse_from(uri.data());
  CHECK(r);
  CHECK(u.fragment == "row=4");

  uri = "https://example.com?name=tom$";
  r = u.parse_from(uri.data());
  CHECK(r);

  uri = "https://example.com?name=tom!";
  r = u.parse_from(uri.data());
  CHECK(r);
}

DOCTEST_MSVC_SUPPRESS_WARNING_WITH_PUSH(4007)
int main(int argc, char **argv) { return doctest::Context(argc, argv).run(); }
DOCTEST_MSVC_SUPPRESS_WARNING_POP
