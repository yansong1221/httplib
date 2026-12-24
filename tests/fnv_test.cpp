#include "util/fnv.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string_view>

TEST_CASE("util::fnv1a_hex matches known values", "[fnv]")
{
    using httplib::util::fnv1a_hex;
    REQUIRE(fnv1a_hex("") == "cbf29ce484222325");
    REQUIRE(fnv1a_hex("abc") == "e71fa2190541574b");
    REQUIRE(fnv1a_hex("https://example.com/path") == "161539ce82329923");
    REQUIRE(fnv1a_hex(std::string_view("\x80\xff", 2)) == "09e5c907b65d72e0");
}
