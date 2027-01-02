/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
 * Author: Thun Lu <thun.lu@zohomail.cn>
 * Repo:   https://github.com/thun-res/vlink
 *  _    __   __      _           __
 * | |  / /  / /     (_) ____    / /__
 * | | / /  / /     / / / __ \  / //_/
 * | |/ /  / /___  / / / / / / / ,<
 * |___/  /_____/ /_/ /_/ /_/ /_/|_|
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// NOLINTBEGIN

#include "./impl/url_parser.h"

#include <doctest/doctest.h>

#include <map>
#include <string>

#include "../common_test.h"

namespace {

constexpr UrlParser::Category kH = UrlParser::Category::kHierarchical;
constexpr UrlParser::Category kN = UrlParser::Category::kNonHierarchical;
constexpr UrlParser::Separator kAmp = UrlParser::Separator::kAmpersand;
constexpr UrlParser::Separator kSemi = UrlParser::Separator::kSemicolon;

}  // namespace

TEST_SUITE("impl-UrlParser") {
  TEST_CASE("simple hierarchical url is decomposed into transport host path") {
    const std::string url = "shm://vehicle/speed";
    UrlParser p(url);

    CHECK_EQ(p.get_transport(), "shm");
    CHECK_EQ(p.get_host(), "vehicle");
    CHECK_EQ(p.get_path(), "speed");
    CHECK_EQ(p.get_port(), 0);
    CHECK(p.get_query().empty());
    CHECK(p.get_fragment().empty());
    CHECK(p.get_username().empty());
    CHECK(p.get_password().empty());
    CHECK_EQ(p.get_category(), kH);
    CHECK(p.get_query_dictionary().empty());
    CHECK_THROWS((void)p.get_content());
  }

  TEST_CASE("query parameters are parsed into dictionary") {
    UrlParser p("dds://topic/sub/path.with-dots_and_underscores?key=value&key2=val2");

    CHECK_EQ(p.get_transport(), "dds");
    CHECK_EQ(p.get_host(), "topic");
    CHECK_EQ(p.get_path(), "sub/path.with-dots_and_underscores");
    CHECK(p.get_fragment().empty());

    const auto& dict = p.get_query_dictionary();
    REQUIRE_EQ(dict.count("key"), 1u);
    REQUIRE_EQ(dict.count("key2"), 1u);
    CHECK_EQ(dict.at("key"), "value");
    CHECK_EQ(dict.at("key2"), "val2");
  }

  TEST_CASE("host-only url with no path produces empty path") {
    UrlParser p("fdbus://my_service");

    CHECK_EQ(p.get_transport(), "fdbus");
    CHECK_EQ(p.get_host(), "my_service");
    CHECK(p.get_path().empty());
    CHECK_EQ(p.to_string(), "fdbus://my_service");
  }

  TEST_CASE("transport-only authority with no host produces empty host") {
    UrlParser p("intra://");

    CHECK_EQ(p.get_transport(), "intra");
    CHECK(p.get_host().empty());
  }

  TEST_CASE("single query parameter is placed in dictionary") {
    UrlParser p("intra://test1?event=hello");

    CHECK_EQ(p.get_transport(), "intra");
    CHECK_EQ(p.get_host(), "test1");

    const auto& dict = p.get_query_dictionary();
    REQUIRE_EQ(dict.count("event"), 1u);
    CHECK_EQ(dict.at("event"), "hello");
  }

  TEST_CASE("fragment component is extracted correctly") {
    UrlParser p("url://host/path#fragment");

    CHECK_EQ(p.get_transport(), "url");
    CHECK_EQ(p.get_fragment(), "fragment");
    CHECK(p.get_query().empty());
  }

  TEST_CASE("bare user-at-host without colon throws runtime error") {
    CHECK_THROWS_AS(UrlParser("transport://user@host"), std::runtime_error);
  }

  TEST_CASE("url with all components is fully decomposed") {
    UrlParser p("dds://admin:secret@192.168.1.1:7400/vehicle/speed?qos=reliable#section1");

    CHECK_EQ(p.get_transport(), "dds");
    CHECK_EQ(p.get_username(), "admin");
    CHECK_EQ(p.get_password(), "secret");
    CHECK_EQ(p.get_host(), "192.168.1.1");
    CHECK_EQ(p.get_port(), 7400);
    CHECK_EQ(p.get_path(), "vehicle/speed");
    CHECK_EQ(p.get_fragment(), "section1");
    CHECK_EQ(p.get_query_dictionary().at("qos"), "reliable");
  }

  TEST_CASE("port boundaries and authority without path") {
    CHECK_EQ(UrlParser("someip://host:0/path").get_port(), 0);
    CHECK_EQ(UrlParser("someip://host:65535/path").get_port(), 65535);
    UrlParser p("someip://localhost:8080");
    CHECK_EQ(p.get_port(), 8080);
    CHECK_EQ(p.get_host(), "localhost");
  }

  TEST_CASE("semicolon separator handles three parameters") {
    UrlParser p("url://host/path?x=10;y=20;z=30", kH, kSemi);

    const auto& dict = p.get_query_dictionary();
    CHECK_EQ(dict.size(), 3u);
    CHECK_EQ(dict.at("x"), "10");
    CHECK_EQ(dict.at("y"), "20");
    CHECK_EQ(dict.at("z"), "30");
  }

  TEST_CASE("ampersand separator does not split on semicolon character") {
    UrlParser p("url://host/path?a=1;b=2", kH, kAmp);

    CHECK_EQ(p.get_query_dictionary().size(), 1u);
  }

  TEST_CASE("query key without equals sign is stored with empty string value") {
    UrlParser p("url://host/path?flag", kH, kAmp);

    const auto& dict = p.get_query_dictionary();
    REQUIRE_EQ(dict.count("flag"), 1u);
    CHECK(dict.at("flag").empty());
  }

  TEST_CASE("query and fragment coexist in the same url") {
    UrlParser p("dds://host/path?key=val#frag");

    CHECK_EQ(p.get_query_dictionary().at("key"), "val");
    CHECK_EQ(p.get_fragment(), "frag");
    CHECK_EQ(p.to_string(), "dds://host/path?key=val#frag");
  }

  TEST_CASE("non-hierarchical url stores transport and content") {
    UrlParser p("mailto:user@example.com", kN);

    CHECK_EQ(p.get_transport(), "mailto");
    CHECK_EQ(p.get_category(), kN);
    CHECK_FALSE(p.get_content().empty());
  }

  TEST_CASE("component-map constructor builds url from explicit parts") {
    std::map<UrlParser::Component, std::string> comps;
    comps[UrlParser::Component::kTransport] = "dds";
    comps[UrlParser::Component::kHost] = "my_host";
    comps[UrlParser::Component::kPath] = "my/path";

    UrlParser p(comps, kH, false);

    CHECK_EQ(p.get_transport(), "dds");
    CHECK_EQ(p.get_host(), "my_host");
    CHECK_EQ(p.to_string(), "dds://my_host/my/path");

    comps[UrlParser::Component::kPath] = "/my/path";
    UrlParser rooted(comps, kH, true);
    CHECK_EQ(rooted.get_path(), "my/path");
    CHECK_EQ(rooted.to_string(), p.to_string());
  }

  TEST_CASE("component-map constructor reads port query and fragment with an empty path") {
    std::map<UrlParser::Component, std::string> comps;
    comps[UrlParser::Component::kTransport] = "intra";
    comps[UrlParser::Component::kHost] = "host";
    comps[UrlParser::Component::kPath] = "";
    comps[UrlParser::Component::kQuery] = "key=value";
    comps[UrlParser::Component::kPort] = "9090";
    comps[UrlParser::Component::kFragment] = "ipc";

    UrlParser p(comps, kH, false);

    const auto& dict = p.get_query_dictionary();
    REQUIRE_EQ(dict.count("key"), 1u);
    CHECK_EQ(dict.at("key"), "value");
    CHECK_EQ(p.get_port(), 9090);
    CHECK_EQ(p.get_fragment(), "ipc");
  }

  TEST_CASE("copy-and-replace constructor overrides selected components") {
    UrlParser original("shm://vehicle/speed");
    std::map<UrlParser::Component, std::string> repl;
    repl[UrlParser::Component::kTransport] = "dds";

    UrlParser modified(original, repl);

    CHECK_EQ(modified.get_transport(), "dds");
    CHECK_EQ(modified.get_host(), original.get_host());
    CHECK_EQ(modified.get_path(), original.get_path());
  }

  TEST_CASE("copy-and-replace updates host and fragment and rebuilds the query dictionary") {
    UrlParser original("dds://host/path?old=value#old_frag");
    std::map<UrlParser::Component, std::string> repl;
    repl[UrlParser::Component::kHost] = "new_host";
    repl[UrlParser::Component::kQuery] = "new=data";
    repl[UrlParser::Component::kFragment] = "new_frag";

    UrlParser modified(original, repl);

    CHECK_EQ(modified.get_host(), "new_host");
    CHECK_EQ(modified.get_transport(), "dds");
    CHECK_EQ(modified.get_query(), "new=data");
    CHECK_EQ(modified.get_query_dictionary().count("old"), 0u);
    REQUIRE_EQ(modified.get_query_dictionary().count("new"), 1u);
    CHECK_EQ(modified.get_query_dictionary().at("new"), "data");
    CHECK_EQ(modified.get_fragment(), "new_frag");
  }

  TEST_CASE("constructor rejects malformed transport prefixes") {
    CHECK_THROWS_AS(UrlParser(""), std::runtime_error);
    CHECK_THROWS_AS(UrlParser("noscheme"), std::runtime_error);
    CHECK_THROWS_AS(UrlParser(":host/path"), std::runtime_error);
    CHECK_THROWS_AS(UrlParser("ab*cd://host"), std::runtime_error);
  }

  TEST_CASE("constructor rejects malformed port values") {
    CHECK_THROWS_AS(UrlParser("someip://host:12a4/path"), std::runtime_error);
    CHECK_THROWS_AS(UrlParser("someip://host:99999/path"), std::runtime_error);
  }

  TEST_CASE("constructor rejects a duplicate query key") {
    CHECK_THROWS_AS(UrlParser("dds://host/path?k=1&k=2"), std::runtime_error);
  }

  TEST_CASE("bracketed IPv6 host is parsed and an unterminated bracket throws") {
    UrlParser p("dds://[::1]/path");
    CHECK_NE(p.get_host().find("::1"), std::string::npos);

    CHECK_THROWS_AS(UrlParser("dds://[::1/path"), std::runtime_error);
  }

  TEST_CASE("hierarchical getters throw on a non-hierarchical url") {
    UrlParser p("urn:example", kN);

    CHECK_EQ(p.get_content(), "example");
    CHECK_THROWS_AS((void)p.get_username(), std::runtime_error);
    CHECK_THROWS_AS((void)p.get_password(), std::runtime_error);
    CHECK_THROWS_AS((void)p.get_host(), std::runtime_error);
    CHECK_THROWS_AS((void)p.get_port(), std::runtime_error);
    CHECK_THROWS_AS((void)p.get_path(), std::runtime_error);
  }

  TEST_CASE("to_string emits credentials port and non-hierarchical content") {
    CHECK_NE(UrlParser("dds://u:p@host/path").to_string().find("u:p@"), std::string::npos);
    CHECK_NE(UrlParser("dds://host:7400/path").to_string().find(":7400"), std::string::npos);
    CHECK_NE(UrlParser("mailto:a@b", kN).to_string().find("mailto:"), std::string::npos);
  }

  TEST_CASE("component-map constructor rejects malformed component sets") {
    std::map<UrlParser::Component, std::string> empty_transport;
    empty_transport[UrlParser::Component::kTransport] = "";
    empty_transport[UrlParser::Component::kHost] = "host";
    empty_transport[UrlParser::Component::kPath] = "p";
    CHECK_THROWS_AS(UrlParser(empty_transport, kH, false), std::runtime_error);

    std::map<UrlParser::Component, std::string> content_on_hier;
    content_on_hier[UrlParser::Component::kTransport] = "dds";
    content_on_hier[UrlParser::Component::kContent] = "c";
    CHECK_THROWS_AS(UrlParser(content_on_hier, kH, false), std::runtime_error);

    std::map<UrlParser::Component, std::string> lone_user;
    lone_user[UrlParser::Component::kTransport] = "dds";
    lone_user[UrlParser::Component::kHost] = "host";
    lone_user[UrlParser::Component::kPath] = "p";
    lone_user[UrlParser::Component::kUsername] = "u";
    CHECK_THROWS_AS(UrlParser(lone_user, kH, false), std::runtime_error);

    std::map<UrlParser::Component, std::string> missing_path;
    missing_path[UrlParser::Component::kTransport] = "dds";
    missing_path[UrlParser::Component::kHost] = "host";
    CHECK_THROWS_AS(UrlParser(missing_path, kH, false), std::runtime_error);
  }

  TEST_CASE("component-map constructor builds a non-hierarchical url with credentials") {
    std::map<UrlParser::Component, std::string> non_hier;
    non_hier[UrlParser::Component::kTransport] = "mailto";
    non_hier[UrlParser::Component::kContent] = "user@example.com";

    UrlParser p(non_hier, kN, false);

    CHECK_EQ(p.get_transport(), "mailto");
    CHECK_EQ(p.get_content(), "user@example.com");

    std::map<UrlParser::Component, std::string> with_auth;
    with_auth[UrlParser::Component::kTransport] = "dds";
    with_auth[UrlParser::Component::kHost] = "host";
    with_auth[UrlParser::Component::kPath] = "p";
    with_auth[UrlParser::Component::kUsername] = "u";
    with_auth[UrlParser::Component::kPassword] = "pw";

    UrlParser auth(with_auth, kH, false);

    CHECK_EQ(auth.get_username(), "u");
    CHECK_EQ(auth.get_password(), "pw");
  }

  TEST_CASE("replacement paths preserve the authority separator") {
    UrlParser empty_auth("file:///tmp/demo");
    CHECK_EQ(UrlParser(empty_auth, {{UrlParser::Component::kPath, "var/log"}}).to_string(), "file:///var/log");

    for (const auto* url : {"dds://host:7400", "dds://host:7400/a"}) {
      UrlParser original(url);
      CHECK_EQ(UrlParser(original, {{UrlParser::Component::kPath, "topic"}}).to_string(), "dds://host:7400/topic");
      CHECK_EQ(UrlParser(original, {{UrlParser::Component::kPath, "/topic"}}).to_string(), "dds://host:7400/topic");
      CHECK_EQ(UrlParser(original, {{UrlParser::Component::kPath, "//a"}}).to_string(), "dds://host:7400//a");
    }
  }
}

// NOLINTEND
