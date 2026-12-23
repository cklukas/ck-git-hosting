// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// Which requests the dashboard answers, and which of them may change something.
#include <optional>
#include <string>
#include <vector>

#include "ckgit/http_guard.hpp"
#include "ckgit/web_renderer.hpp"
#include "web_fixture.hpp"

namespace {
using ckgit::HttpHostKind;
using ckgit::HttpHostPolicy;
using ckgit::RequestGuard;
using web_fixture::require;

const std::string kCancel = "/project/demo/ci/00000000000000000001-abcdabcd/cancel";

ckgit::HttpRequest request(const std::string& head) {
  const auto parsed = ckgit::parseReadOnlyHttpRequest(head + "\r\n");
  require(parsed.has_value(), "test request parses: " + head);
  return *parsed;
}

HttpHostKind kind(const HttpHostPolicy& policy, const std::string& host, const std::string& more = {}) {
  return policy.classify(request("GET / HTTP/1.1\r\nHost: " + host + "\r\n" + more));
}

void testHosts() {
  const HttpHostPolicy plain;
  for (const auto* host : {"127.0.0.1", "127.0.0.1:8420", "127.0.0.1:51234", "127.8.9.1", "localhost:1", "LOCALHOST.",
                           "ck.localhost", "[::1]", "[::1]:8420"}) {
    require(kind(plain, host) == HttpHostKind::kLoopback, std::string("loopback name: ") + host);
  }
  for (const auto* host : {"rebind.example", "rebind.example:8420", "127.0.0.1.example", "localhost.example", "192.168.1.5",
                           "server", "server.local", "127.0.0.1@evil.example", "127.0.0.1:0", "127.0.0.1:99999", "127.0.0.1:",
                           "127.1", "0127.0.0.1", "[::1", "[::1]evil", "[::2]", "a..b", ".", "a b", "a,localhost"}) {
    require(kind(plain, host) == HttpHostKind::kRefused, std::string("not a name of this server: ") + host);
  }
  require(plain.classify(request("GET / HTTP/1.0\r\n")) == HttpHostKind::kLoopback, "HTTP/1.0 needs no Host");

  const HttpHostPolicy named(*ckgit::parseHttpHostList("git.example.org, [2001:DB8::7],10.0.0.4"));
  for (const auto* host : {"git.example.org", "GIT.example.org:443", "git.example.org.", "[2001:db8::7]:8443", "10.0.0.4"}) {
    require(kind(named, host) == HttpHostKind::kPublic, std::string("configured name: ") + host);
  }
  require(kind(named, "www.git.example.org") == HttpHostKind::kRefused &&
              kind(named, "example.org") == HttpHostKind::kRefused, "neither parents nor children of a configured name");
  // A proxy may forward to the server's own address, but its readers are not local.
  for (const auto* header : {"X-Forwarded-For: 203.0.113.9\r\n", "Forwarded: for=203.0.113.9\r\n", "Via: 1.1 proxy\r\n",
                             "X-Real-IP: 203.0.113.9\r\n"}) {
    require(kind(plain, "127.0.0.1:8420", header) == HttpHostKind::kPublic, std::string("proxied: ") + header);
    require(kind(plain, "git.example.org", header) == HttpHostKind::kRefused, "a proxy header opens no other name");
  }

  HttpHostPolicy network;
  network.acceptPrivateNames();
  network.accept("pages.example.org");
  for (const auto* host : {"rpi4", "rpi4:8421", "rpi4.local", "nas.home.arpa", "nas.lan:80", "192.168.1.5:8421", "[fe80::1]",
                           "pages.example.org", "127.0.0.1"}) {
    require(kind(network, host) != HttpHostKind::kRefused, std::string("private network name: ") + host);
  }
  require(kind(network, "rebind.example") == HttpHostKind::kRefused && kind(network, "local.example") == HttpHostKind::kRefused &&
              kind(network, "1.2.3.4.example") == HttpHostKind::kRefused, "public names are refused on a private network");

  for (const auto* bad : {"", "https://git.example.org", "git.example.org:443", "git.example.org/", "a,,b", "*", "a b", "[::g]"}) {
    require(!ckgit::parseHttpHostList(bad), std::string("not a host list: ") + bad);
  }
  require(ckgit::formatHttpHostList(*ckgit::parseHttpHostList("B.example,a.example, b.example.")) == "b.example,a.example",
          "a host list is normalized");
}

void testAdmission() {
  const RequestGuard guard(HttpHostPolicy({"git.example.org"}));
  const auto admit = [](const RequestGuard& by, const std::string& headers, const std::string& form,
                        const std::string& target = kCancel, const std::string& method = "POST") {
    const auto parsed = request(method + " " + target + " HTTP/1.1\r\n" + headers);
    return by.admit(parsed, ckgit::parseHttpRoute(target), form);
  };
  const std::string token = "token=" + guard.formToken();
  const std::string local = "Host: 127.0.0.1:8420\r\n";
  const std::string origin = "Origin: http://127.0.0.1:8420\r\n";
  const std::string same = "Sec-Fetch-Site: same-origin\r\n";
  require(guard.formToken().size() == 32 && RequestGuard(HttpHostPolicy{}).formToken() != guard.formToken(),
          "every process has its own token");

  // Accepted: everything a browser sends for a form on our own page, with
  // whatever it leaves out.
  for (const auto& headers : {local + origin + same, local + origin, local + same, local,
                              local + "Origin: null\r\n" + same,
                              std::string("Host: LocalHost:8420\r\nOrigin: http://localhost:8420\r\n"),
                              std::string("Host: [::1]\r\nOrigin: http://[::1]:80\r\n")}) {
    const auto admission = admit(guard, headers, token);
    require(admission.admitted() && admission.action && admission.actions_allowed, "own form is accepted: " + headers);
  }
  // Refused even with a valid token.
  for (const auto& headers : {
           local + "Origin: null\r\n", local + "Origin: null\r\nSec-Fetch-Site: cross-site\r\n",
           local + "Origin: null\r\nSec-Fetch-Site: same-site\r\n", local + origin + "Sec-Fetch-Site: cross-site\r\n",
           local + origin + "Sec-Fetch-Site: same-site\r\n", local + origin + "Sec-Fetch-Site: none\r\n",
           local + origin + same + "Sec-Fetch-Site: cross-site\r\n",
           local + "Origin: http://127.0.0.1:8421\r\n" + same, local + "Origin: http://localhost:8420\r\n",
           local + "Origin: https://127.0.0.1:8420\r\n", local + "Origin: http://127.0.0.1:8420@evil.example\r\n",
           local + "Origin: http://127.0.0.1:8420/path\r\n", local + "Origin: http://[::1]evil.example\r\n",
           local + "Origin: http://evil.example\r\n"}) {
    const auto admission = admit(guard, headers, token);
    require(admission.status == 403 && !admission.action, "foreign form is refused: " + headers);
  }
  // The token is needed whatever the other headers say.
  for (const auto& form : {std::string(), std::string("token="), "token=" + std::string(32, '0'), token + "0",
                           token.substr(0, token.size() - 1), "x" + token, std::string("token=%zz")}) {
    require(admit(guard, local + origin + same, form).status == 403, "a form without the token is refused: " + form);
  }
  require(admit(guard, local + same, "a=b&" + token + "&c=d").admitted(), "the token may stand between other fields");

  // Method and route.
  require(admit(guard, local, {}, kCancel, "GET").status == 405 && admit(guard, local, token, "/").status == 405 &&
              admit(guard, local, token, "/no/such/page").status == 405, "actions take POST only, and only actions do");
  for (const auto* method : {"GET", "HEAD"}) {
    const auto admission = admit(guard, local, {}, "/project/demo", method);
    require(admission.admitted() && !admission.action && admission.actions_allowed, "reading needs no token");
  }

  // Through a public name everything can be read and nothing changed.
  const std::string named = "Host: git.example.org\r\nOrigin: https://git.example.org\r\n" + same;
  const auto reading = admit(guard, named, {}, "/project/demo", "GET");
  require(reading.admitted() && reading.host == HttpHostKind::kPublic && !reading.actions_allowed, "public readers may read");
  require(admit(guard, named, token).status == 403, "actions are local by default");
  require(admit(guard, local + "X-Forwarded-For: 203.0.113.9\r\n" + origin + same, token).status == 403,
          "a proxy that hides its public name does not make its readers local");
  const RequestGuard open(HttpHostPolicy({"git.example.org"}), true);
  const std::string open_token = "token=" + open.formToken();
  require(admit(open, named, open_token).admitted() && !admit(open, named, token).admitted() &&
              !admit(open, "Host: git.example.org:8443\r\nOrigin: https://git.example.org\r\n", open_token).admitted(),
          "public actions can be allowed and keep every other check");

  const auto refused = admit(guard, "Host: rebind.example:8420\r\n", {}, "/", "GET");
  require(refused.status == 421 && refused.message.find("\"rebind.example\"") != std::string::npos &&
              refused.message.find("http_hosts=rebind.example") != std::string::npos, "the refusal names the key to set");
  require(admit(guard, "Host: rebind.example\r\n", token).status == 421, "a foreign name cannot act either");

  ckgit::RefusedHosts seen;
  const auto named_request = [&](const std::string& host) { return request("GET / HTTP/1.1\r\nHost: " + host + "\r\n"); };
  require(seen.firstTime(named_request("a.example")) && !seen.firstTime(named_request("A.example:1")), "one warning per name");
  int reported = 0;
  for (int i = 0; i < 1000; ++i) reported += seen.firstTime(named_request("n" + std::to_string(i) + ".example"));
  require(reported < 100, "the number of warnings is bounded");
}

void testForms() {
  const auto parse = [](const std::string& method, const std::string& length,
                        ckgit::HttpTargetMode mode = ckgit::HttpTargetMode::kStrict) {
    return ckgit::parseReadOnlyHttpRequest(method + " / HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + length + "\r\n\r\n", mode);
  };
  require(parse("POST", "4096") && parse("POST", "4096")->content_length == 4096, "a form of 4 KiB fits");
  require(!parse("POST", "4097") && !parse("POST", "-1") && !parse("POST", "99999999999999999999") && !parse("GET", "1") &&
              !parse("HEAD", "1") && !parse("POST", "1", ckgit::HttpTargetMode::kStaticSite),
          "larger forms and bodies of other requests are refused");

  ckgit::setPageActions("0123abcd");
  const auto form = ckgit::actionForm("/project/a/ci/1/cancel", "<button>Go</button>");
  require(form == "<form method=\"post\" action=\"/project/a/ci/1/cancel\"><input type=\"hidden\" name=\"token\" "
                  "value=\"0123abcd\"><button>Go</button></form>", "a form carries the token");
  ckgit::setPageActions(std::nullopt);
  const auto note = ckgit::actionForm("/project/a/ci/1/cancel", "<button>Go</button>");
  require(note.find("<form") == std::string::npos && note.find("<button") == std::string::npos &&
              note.find("ckgit web") != std::string::npos, "a reader who may not act is told where it works");
}

}  // namespace

void testHttpGuard() {
  testHosts();
  testAdmission();
  testForms();
}
