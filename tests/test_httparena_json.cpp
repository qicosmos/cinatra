#include <string>

#include "doctest/doctest.h"
#include "json_round_trip.hpp"

TEST_CASE("HttpArena transforms every array once, including the root") {
  std::string output;
  constexpr auto doc = R"([{"a":[1,2,3,4]},[[],{},null],true,["x"]])";
  REQUIRE(httparena::round_trip_json(doc, 2, output));
  CHECK(output == R"([[{},[],null],{"a":[2,1,4,3]},["x"],true])");
  REQUIRE(httparena::round_trip_json(doc, 0, output));
  CHECK(output == R"([["x"],true,[null,{},[]],{"a":[4,3,2,1]}])");
  REQUIRE(httparena::round_trip_json("[0,1,2,3]", 999999999, output));
  CHECK(output == "[2,1,0,3]");
}

TEST_CASE("HttpArena rejects invalid documents and resets the parser") {
  std::string output;
  for (auto bad : {"", "true", "[1,]", "{", "[1]x", R"(["\uD800"])"}) {
    CHECK_FALSE(httparena::round_trip_json(bad, 1, output));
    REQUIRE(httparena::round_trip_json(R"({"\u0061":[-9007199254740991,0.5]})",
                                       0, output));
    const auto doc = iguana::json::parse(output);
    const auto values = doc.at("a");
    REQUIRE(values.size() == 2);
    CHECK(values.at(0).is_double());
    CHECK(values.at(0).get<double>() == 0.5);
    CHECK(values.at(1).is_integer());
    CHECK(values.at(1).get<int64_t>() == -9007199254740991LL);
  }
}
