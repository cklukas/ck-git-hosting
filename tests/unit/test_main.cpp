// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <arpa/inet.h>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "ckgit/authorized_keys.hpp"
#include "ckgit/client_config.hpp"
#include "ckgit/client_state.hpp"
#include "ckgit/control_rpc.hpp"
#include "ckgit/git_repository.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/http_request.hpp"
#include "ckgit/metadata_store.hpp"
#include "ckgit/process.hpp"
#include "ckgit/ref_status.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/remote_url.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_identity.hpp"
#include "ckgit/ssh_command.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"
#include "ckgit/web_renderer.hpp"
#include "../hang_guard.hpp"

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
  if (!condition) {
    ++failures;
    std::cerr << "FAIL: " << message << "\n";
  }
}

void expectEqual(const std::string& actual, const std::string& expected,
                 const std::string& message) {
  expect(actual == expected, message + " (expected '" + expected + "', got '" + actual + "')");
}

void runGit(const std::filesystem::path& path, std::initializer_list<std::string> arguments) {
  std::vector<std::string> command{"git", "-C", path.string()};
  command.insert(command.end(), arguments.begin(), arguments.end());
  const auto result = ckgit::runProcess(command);
  if (result.exit_code != 0 || result.timed_out) {
    throw std::runtime_error("test Git command failed: " + result.output);
  }
}

std::filesystem::path testDirectory() {
  const auto temporary_root = std::filesystem::temp_directory_path();
  // The Makefile exports the approved build root; every test file must stay
  // beneath it so a workstation never receives scratch data elsewhere.
  const char* configured_root = std::getenv("CKGIT_TEST_ROOT");
  const std::string required_prefix = configured_root == nullptr || *configured_root == '\0'
                                          ? std::string("/Volumes/PRO-BLADE/tmp")
                                          : std::string(configured_root);
  const auto root_string = temporary_root.string();
  if (root_string.rfind(required_prefix, 0) != 0) {
    throw std::runtime_error("TMPDIR must be beneath " + required_prefix);
  }
  const auto directory = temporary_root / ("ckgit-unit-" + std::to_string(getpid()));
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  std::filesystem::create_directories(directory / "outer" / "nested");
  return directory;
}

void testValidation() {
  expect(ckgit::isValidProjectName("cworks"), "ordinary name is valid");
  expect(ckgit::isValidProjectName("ck_git-hosting.2"), "portable punctuation is valid");
  expect(!ckgit::isValidProjectName(".hidden"), "dot-prefixed name is rejected");
  expect(!ckgit::isValidProjectName("trailing."), "trailing-dot name is rejected");
  expect(!ckgit::isValidProjectName("a..b"), "traversal-like name is rejected");
  expect(!ckgit::isValidProjectName("project.git"), "git suffix is rejected");
  expect(!ckgit::isValidProjectName("../escape"), "path separator is rejected");
  expect(!ckgit::isValidProjectName("CON"), "reserved name is rejected");
  expect(!ckgit::isValidProjectName("con.txt"), "reserved basename with extension is rejected");
  expect(!ckgit::isValidProjectName("nul.1"), "reserved nul.1 is rejected");
  expect(!ckgit::isValidProjectName("LPT9.tar"), "reserved LPT9 with extension is rejected");
  expect(ckgit::isValidProjectName("console.txt"), "non-reserved prefix with extension is valid");
  expect(ckgit::isValidProjectName("com10"), "com10 is not a reserved device name");
  expect(ckgit::isValidClientId("mac-studio_2"), "client id is valid");
  expect(!ckgit::isValidClientId("-bad"), "option-like client id is rejected");
}

void testRemoteUrls() {
  const auto scp = ckgit::parseRemoteUrl("ckgit", "git@rpi4:project.git");
  expect(scp.transport == ckgit::RemoteTransport::kScpLikeSsh, "SCP SSH URL is recognized");
  expectEqual(scp.user, "git", "SCP user parsed");
  expectEqual(scp.host, "rpi4", "SCP host parsed");
  expectEqual(scp.path, "project.git", "SCP path parsed");

  const auto uri = ckgit::parseRemoteUrl("ckgit", "ssh://git@rpi4:2222/team/project.git");
  expect(uri.transport == ckgit::RemoteTransport::kSshUrl, "SSH URI is recognized");
  expect(uri.port.has_value() && *uri.port == 2222, "SSH URI port parsed");
  expectEqual(uri.path, "team/project.git", "SSH URI path parsed");

  const auto local = ckgit::parseRemoteUrl("origin", "/Volumes/repos/project.git");
  expect(local.transport == ckgit::RemoteTransport::kOther, "local path is not SSH");
  expectEqual(ckgit::redactRemoteUrl("https://user:secret@example.test/project.git"),
              "https://user:***@example.test/project.git", "password is redacted");
}

void testClientConfig() {
  const auto directory = testDirectory();
  try {
    const auto config_path = directory / "client.ini";
    {
      std::ofstream config(config_path);
      config << "schema_version=1\n"
             << "client_id=mac-studio\n"
             << "display_name=Mac Studio\n"
             << "server=ckgit@rpi4\n"
             << "remote_name=ckgit\n"
             << "scan_root=/Users/example/git\n"
             << "scan_root=/Volumes/PRO-BLADE/git\n"
             << "exclude=*/node_modules/*\n"
             << "public_path_mode=basename\n";
    }
    const auto config = ckgit::loadClientConfig(config_path);
    expect(config.client_id == "mac-studio", "client configuration preserves client ID");
    expect(config.scan_roots.size() == 2, "client configuration preserves repeated scan roots");
    expect(config.exclusions.size() == 1, "client configuration preserves exclusions");
    expect(!config.expose_full_paths, "client configuration applies basename privacy mode");
    expect(config.config_directory == directory,
           "client configuration records the absolute directory that owns its lock and selections");

    const auto invalid_path = directory / "invalid.ini";
    {
      std::ofstream invalid(invalid_path);
      invalid << "schema_version=1\nclient_id=mac\ndisplay_name=Mac\nserver=ckgit@rpi4\n"
              << "remote_name=ckgit\nunknown=value\n";
    }
    bool rejected_unknown = false;
    try {
      static_cast<void>(ckgit::loadClientConfig(invalid_path));
    } catch (const std::exception&) {
      rejected_unknown = true;
    }
    expect(rejected_unknown, "client configuration rejects unknown fields");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

void testRefStatus() {
  const std::string first_id(40, 'a');
  const std::string second_id(40, 'b');
  const auto refs = ckgit::parseRefsControlResponse(
      "ok 2\nrefs/heads/main " + first_id + "\nrefs/tags/v1 " + second_id + "\n");
  expect(refs.size() == 2, "valid ref control response is parsed");

  const auto comparison = ckgit::compareRefTips(
      {ckgit::RefTip{"refs/heads/main", first_id}, ckgit::RefTip{"refs/heads/local", second_id}},
      {ckgit::RefTip{"refs/heads/main", first_id}, ckgit::RefTip{"refs/heads/remote", second_id}});
  expect(comparison.size() == 3, "ref comparison includes the union of names");
  expect(comparison[0].relation == ckgit::RefRelation::kLocalOnly,
         "local-only ref is explicitly classified");
  expect(comparison[1].relation == ckgit::RefRelation::kEqual,
         "equal ref is explicitly classified");
  expect(comparison[2].relation == ckgit::RefRelation::kServerOnly,
         "server-only ref is explicitly classified");

  std::string large = "ok 3000\n";
  for (int index = 0; index < 3000; ++index) {
    large += "refs/tags/release-" + std::to_string(index) + " " + first_id + "\n";
  }
  expect(large.size() > 4096 && ckgit::parseRefsControlResponse(large).size() == 3000,
         "a listing of thousands of refs is accepted within the bounded response");
  bool rejected_count = false;
  try {
    static_cast<void>(ckgit::parseRefsControlResponse("ok 2\nrefs/heads/main " + first_id + "\n"));
  } catch (const std::exception&) {
    rejected_count = true;
  }
  expect(rejected_count, "ref response rejects a mismatched count");

  ckgit::ClientConfig config;
  config.server = "ckgit@rpi4";
  const auto matched = ckgit::projectForConfiguredServerRemote(
      ckgit::parseRemoteUrl("ckgit", "ckgit@rpi4:cworks.git"), config);
  expect(matched.has_value() && *matched == "cworks", "paired server remote is recognized exactly");
  const auto rejected = ckgit::projectForConfiguredServerRemote(
      ckgit::parseRemoteUrl("ckgit", "ckgit@not-rpi4:cworks.git"), config);
  expect(!rejected.has_value(), "wrong SSH host is never treated as paired");
  expect(ckgit::hostedRepositoryUrl(config.server, "--config") == "ckgit@rpi4:./--config.git",
         "option-looking projects use a transport path accepted by Git");
  const auto dash = ckgit::projectForConfiguredServerRemote(
      ckgit::parseRemoteUrl("ckgit", "ckgit@rpi4:./--config.git"), config);
  expect(dash && *dash == "--config", "safe option-looking transport path retains project identity");
  expect(!ckgit::projectForConfiguredServerRemote(
      ckgit::parseRemoteUrl("ckgit", "ckgit@rpi4:./../escape.git"), config), "transport escape never admits traversal");
}

void testWebRenderer() {
  const std::string rendered = ckgit::renderProjectTable(
      {ckgit::ProjectSummary{"<script>alert(1)</script>", "main", true, 3, 2, 0, {}, {}},
       ckgit::ProjectSummary{"safe", "missing", false, 0, 0, 0, {}, {}}});
  expect(rendered.find("&lt;script&gt;alert(1)&lt;/script&gt;") != std::string::npos,
         "project table HTML-escapes project names");
  expect(rendered.find("<script>") == std::string::npos,
         "project table does not emit unescaped script markup");
  expect(rendered.find("class=\"project-default ok\">main") != std::string::npos,
         "project table shows valid HEAD state");
  expect(rendered.find("class=\"project-default warn\">missing") != std::string::npos,
         "project table flags invalid HEAD state");
  expect(rendered.find("href=\"/project/safe\"") != std::string::npos,
         "project table links valid project names to their detail page");
  const std::string detail = ckgit::renderProjectDetail(
      ckgit::ProjectSummary{"<project>", "main", true, 1, 0, 0, {}, {}});
  expect(detail.find("<h1>&lt;project&gt;</h1>") != std::string::npos,
         "project detail HTML-escapes project names");
  ckgit::ProjectSummary dated{"dated", "main", true, 1, 0, 0, {}, {}};
  dated.last_commit_epoch_seconds = 1700000000;
  const std::string dated_table = ckgit::renderProjectTable({dated});
  expect(dated_table.find(">Last commit</th>") != std::string::npos &&
             dated_table.find("2023-11-14 22:13 UTC") != std::string::npos,
         "project table shows the last commit time");
  expect(rendered.find("<span class=\"muted\">none</span>") != std::string::npos,
         "project table shows none for an empty repository's last commit");
  ckgit::ProjectSummary registered{"safe", "main", true, 1, 0, 0, {}, {}};
  registered.checkouts.push_back(ckgit::CheckoutMetadata{"mac-studio", "worktree", 1700000000});
  registered.events.push_back(ckgit::StateEvent{1700000000, "checkout-registered", "safe", "mac-studio"});
  const std::string registered_detail = ckgit::renderProjectDetail(registered);
  expect(registered_detail.find("<strong>mac-studio</strong> · <code>worktree</code>") != std::string::npos,
         "project detail renders the latest safe checkout registration");
  expect(registered_detail.find("Checkout registered · <strong>mac-studio</strong>") != std::string::npos,
         "project detail renders safe event metadata without a checkout path");
  expect(registered_detail.find("<code>ckgit clone safe</code>") != std::string::npos &&
             registered_detail.find("ssh_clone_target=user@host") != std::string::npos &&
             registered_detail.find("<code>git clone ") == std::string::npos,
         "an unconfigured clone target shows the ckgit command and precise administrator hint");
  registered.ssh_clone_target = "ckgit@rpi4";
  const std::string clone_detail = ckgit::renderProjectDetail(registered);
  expect(clone_detail.find("<code>ckgit clone safe</code>") != std::string::npos &&
             clone_detail.find("<code>git clone ckgit@rpi4:safe.git</code>") != std::string::npos,
         "project overview offers both ckgit and the configured SSH clone command");
  ckgit::ProjectSummary empty{"empty", "main", false, 0, 0, 0, {}, {}};
  empty.ssh_clone_target = "ckgit@git.example.test";
  const std::string empty_detail = ckgit::renderProjectDetail(empty);
  const auto clone_section = empty_detail.find("class=\"clone-info\"");
  expect(clone_section != std::string::npos &&
             empty_detail.find("class=\"clone-info\"", clone_section + 1) == std::string::npos &&
             empty_detail.find("<code>ckgit clone empty</code>") != std::string::npos &&
             empty_detail.find("<code>git clone ckgit@git.example.test:empty.git</code>") != std::string::npos,
         "empty projects have one consistent clone section with both commands");
  registered.ssh_clone_target = "ckgit@host<script>alert(1)</script>";
  const auto invalid_target_detail = ckgit::renderProjectDetail(registered);
  expect(invalid_target_detail.find("<script>") == std::string::npos &&
             invalid_target_detail.find("<code>git clone ") == std::string::npos &&
             invalid_target_detail.find("ssh_clone_target=user@host") != std::string::npos,
         "invalid presentation data cannot become HTML or a copyable shell command");
  expect(detail.find("<code>ckgit clone ") == std::string::npos,
         "invalid project names cannot become copyable clone commands");
  empty.name = "-dash-project";
  expect(ckgit::renderProjectDetail(empty).find("<code>ckgit clone -- -dash-project</code>") != std::string::npos,
         "dash-prefixed project names are protected from option parsing in copyable commands");
}

void testHttpRequestParser() {
  const auto get = ckgit::parseReadOnlyHttpRequest("GET /project/alpha HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  expect(get.has_value() && get->method == ckgit::HttpMethod::kGet && get->target == "/project/alpha",
         "canonical loopback GET request is accepted");
  const auto head = ckgit::parseReadOnlyHttpRequest(
      "HEAD / HTTP/1.1\r\nHost: example.test\r\nIf-None-Match: \"v1-42\"\r\nContent-Length: 0\r\n\r\n");
  expect(head.has_value() && head->method == ckgit::HttpMethod::kHead && head->if_none_match == "\"v1-42\"",
         "bodyless HEAD request is accepted and If-None-Match is captured");
  const auto post = ckgit::parseReadOnlyHttpRequest(
      "POST /project/demo/ci/00000000000000000001-abcdabcd/cancel HTTP/1.1\r\nHost: 127.0.0.1\r\n"
      "Origin: http://127.0.0.1:8420\r\nContent-Length: 0\r\n\r\n");
  expect(post.has_value() && post->method == ckgit::HttpMethod::kPost &&
             post->origin == "http://127.0.0.1:8420",
         "a POST is accepted and its Origin captured");
  expect(!ckgit::parseReadOnlyHttpRequest("GET / HTTP/1.1\nHost: example.test\n\n").has_value(),
         "bare-LF request framing is rejected");
  expect(!ckgit::parseReadOnlyHttpRequest("GET / HTTP/1.1\r\nHost: example.test\r\nContent-Length: 1\r\n\r\n").has_value(),
         "a GET with a body is rejected");
  expect(!ckgit::parseReadOnlyHttpRequest("GET / HTTP/1.1\r\nHost: one\r\nHost: two\r\n\r\n").has_value(),
         "duplicate HTTP Host headers are rejected");
  expect(!ckgit::parseReadOnlyHttpRequest("GET / HTTP/1.1\r\nHost: example.test\r\nTransfer-Encoding: chunked\r\n\r\n").has_value(),
         "transfer encoding is rejected");
  const auto stripped_query = ckgit::parseReadOnlyHttpRequest("GET /?x=y HTTP/1.1\r\nHost: example.test\r\n\r\n");
  expect(stripped_query.has_value() && stripped_query->target == "/",
         "a ?query is stripped and the path still routes (cache-busting asset requests)");
  const auto stripped_fragment = ckgit::parseReadOnlyHttpRequest("GET /by-name#frag HTTP/1.1\r\nHost: example.test\r\n\r\n");
  expect(stripped_fragment.has_value() && stripped_fragment->target == "/by-name",
         "a #fragment is stripped and the path still routes");
  const auto encoded_pages = ckgit::parseReadOnlyHttpRequest(
      "GET /demo/tags/%C3%BCbersicht%201.html HTTP/1.1\r\nHost: example.test\r\n\r\n");
  expect(encoded_pages.has_value() && encoded_pages->target == "/demo/tags/%C3%BCbersicht%201.html",
         "canonical percent-encoded static site paths are accepted for ck-pagesd and ckdocs serve");
  expect(!ckgit::parseReadOnlyHttpRequest("GET /demo/tags/%2Fevil.html HTTP/1.1\r\nHost: example.test\r\n\r\n").has_value() &&
             !ckgit::parseReadOnlyHttpRequest("GET /demo/tags/%41.html HTTP/1.1\r\nHost: example.test\r\n\r\n").has_value(),
         "encoded slashes and noncanonical escapes in static site paths are rejected");
  const auto overread = ckgit::parseReadOnlyHttpRequest(
      "GET / HTTP/1.1\r\nHost: example.test\r\n\r\nGET /second HTTP/1.1\r\nHost: example.test\r\n\r\n");
  expect(overread.has_value() && overread->target == "/",
         "socket chunk reads past the first header block still parse the first request");
  expect(!ckgit::parseReadOnlyHttpRequest(
              "POST /project/demo/ci/00000000000000000001-abcdabcd/cancel HTTP/1.1\r\nHost: 127.0.0.1:8420\r\n"
              "Origin: http://127.0.0.1:8420\r\nOrigin: http://evil.example\r\nContent-Length: 0\r\n\r\n")
              .has_value(),
         "duplicate Origin headers are rejected");

  // WEB-02: kStaticSite accepts lowercase hex, encoded unreserved bytes, and sub-delims.
  expect(ckgit::parseReadOnlyHttpRequest("GET /demo/caf%c3%a9.html HTTP/1.1\r\nHost: example.test\r\n\r\n",
                                         ckgit::HttpTargetMode::kStaticSite).has_value() &&
             ckgit::parseReadOnlyHttpRequest("GET /demo/%7Euser/photo%20(1).png HTTP/1.1\r\nHost: example.test\r\n\r\n",
                                             ckgit::HttpTargetMode::kStaticSite).has_value() &&
             !ckgit::parseReadOnlyHttpRequest("GET /demo/%00.html HTTP/1.1\r\nHost: example.test\r\n\r\n",
                                              ckgit::HttpTargetMode::kStaticSite).has_value() &&
             !ckgit::parseReadOnlyHttpRequest("GET /demo/%5cevil.html HTTP/1.1\r\nHost: example.test\r\n\r\n",
                                              ckgit::HttpTargetMode::kStaticSite).has_value(),
         "kStaticSite target validation accepts standard RFC 3986 percent-encoding while blocking controls/backslashes");

  // WEB-06: header block up to 16 KiB parses even if trailing pipelined bytes follow.
  const std::string base_req = "GET / HTTP/1.1\r\nHost: example.test\r\nX-Pad: ";
  const std::string max_req = base_req + std::string(16384 - base_req.size() - 4, 'a') + "\r\n\r\n";
  expect(max_req.size() == 16384 &&
             ckgit::parseReadOnlyHttpRequest(max_req).has_value() &&
             ckgit::parseReadOnlyHttpRequest(max_req + "GET /next HTTP/1.1\r\nHost: x\r\n\r\n").has_value() &&
             !ckgit::parseReadOnlyHttpRequest(base_req + std::string(16384 - base_req.size() - 3, 'a') + "\r\n\r\n").has_value(),
         "header block boundary at 16384 bytes is exact and tolerates trailing bytes after CRLFCRLF");

  // WEB-07: HTTP/1.0, combined If-None-Match headers, and RFC 9110 weak ETag comparison.
  const auto http10 = ckgit::parseReadOnlyHttpRequest("GET / HTTP/1.0\r\n\r\n");
  expect(http10.has_value() && http10->method == ckgit::HttpMethod::kGet && http10->target == "/",
         "HTTP/1.0 without Host header is accepted");
  const auto multi_inm = ckgit::parseReadOnlyHttpRequest(
      "GET / HTTP/1.1\r\nHost: example.test\r\nIf-None-Match: \"a\"\r\nIf-None-Match: W/\"b\"\r\n\r\n");
  expect(multi_inm.has_value() && multi_inm->if_none_match == "\"a\", W/\"b\"",
         "multiple If-None-Match headers are combined");
  expect(ckgit::httpEtagMatches("\"abc\"", "\"abc\"") &&
             ckgit::httpEtagMatches("W/\"abc\"", "\"abc\"") &&
             ckgit::httpEtagMatches("\"abc\"", "W/\"abc\"") &&
             ckgit::httpEtagMatches("*", "\"abc\"") &&
             ckgit::httpEtagMatches("\"x,y\", W/\"abc\", \"z\"", "\"abc\"") &&
             ckgit::httpEtagMatches("\"x,y\", \"z\"", "\"x,y\"") &&
             !ckgit::httpEtagMatches("w/\"abc\"", "\"abc\"") &&
             !ckgit::httpEtagMatches("\"other\"", "\"abc\"") &&
             !ckgit::httpEtagMatches("", "\"abc\""),
         "RFC 9110 weak ETag matching handles *, comma lists, quoted commas, and W/ prefixes");
}

void testCheckoutMetadata() {
  const auto directory = testDirectory();
  try {
    const auto state_root = directory / "state";
    std::filesystem::create_directory(state_root);
    if (chmod(state_root.c_str(), 0700) != 0) {
      throw std::runtime_error("could not make metadata fixture private");
    }
    const std::string encoded_path = ckgit::encodeCheckoutPath("project-worktree");
    expect(encoded_path == "70726f6a6563742d776f726b74726565", "checkout paths use a stable hex token");
    expect(ckgit::isValidCheckoutPathToken(encoded_path), "checkout path token is validated after decoding");
    expect(!ckgit::isValidCheckoutPathToken("not-hex"), "invalid checkout token is rejected");
    ckgit::registerCheckout(state_root, "project", "mac-studio", encoded_path);
    const auto metadata = ckgit::loadCheckoutMetadata(state_root, "project");
    expect(metadata.size() == 1, "registered checkout is discoverable from state");
    expect(metadata.size() == 1 && metadata.front().client_id == "mac-studio" &&
               metadata.front().reported_path == "project-worktree" &&
               metadata.front().last_seen_epoch_seconds > 0,
           "checkout record preserves safe client, path, and timestamp fields");
    ckgit::registerCheckout(state_root, "project", "mac-studio", encoded_path);
    bool conflict = false;
    try {
      ckgit::registerCheckout(state_root, "project", "mac-studio", ckgit::encodeCheckoutPath("elsewhere"));
    } catch (const ckgit::CheckoutConflict&) {
      conflict = true;
    }
    expect(conflict, "a host cannot silently register a second checkout for a project");
    expect(ckgit::loadCheckoutMetadata(state_root, "project").front().reported_path == "project-worktree",
           "a refused registration leaves the main checkout unchanged");
    ckgit::registerCheckout(state_root, "project", "laptop", ckgit::encodeCheckoutPath("laptop-worktree"));
    ckgit::registerCheckout(state_root, "other", "mac-studio", ckgit::encodeCheckoutPath("other-worktree"));
    const auto mine = ckgit::loadClientCheckouts(state_root, "mac-studio");
    expect(mine.size() == 2 && mine[0].project_name == "other" && mine[0].reported_path == "other-worktree" &&
               mine[1].project_name == "project" && mine[1].reported_path == "project-worktree",
           "a host retrieves exactly its own registrations, sorted by project");
    expect(ckgit::loadClientCheckouts(state_root, "laptop").size() == 1,
           "another host sees only its own registration");
    ckgit::registerCheckout(state_root, "project", "mac-studio", ckgit::encodeCheckoutPath("/Users/me/git/project-worktree"));
    expect(ckgit::loadCheckoutMetadata(state_root, "project")[1].reported_path == "/Users/me/git/project-worktree",
           "a full path that ends in the registered folder name refreshes the same main checkout");
    ckgit::registerCheckout(state_root, "project", "win-box", ckgit::encodeCheckoutPath("C:\\Users\\me\\project-worktree"));
    ckgit::registerCheckout(state_root, "project", "win-box", ckgit::encodeCheckoutPath("project-worktree"));
    {
      const auto after_win = ckgit::loadClientCheckouts(state_root, "win-box");
      expect(after_win.size() == 1 && after_win.front().reported_path == "C:\\Users\\me\\project-worktree",
             "a basename-only report never overwrites a Windows full checkout path");
    }
    expect(ckgit::sameReportedCheckout("work", "/a/b/work") && ckgit::sameReportedCheckout("/a/b/work/", "/a/b/work") &&
               !ckgit::sameReportedCheckout("/a/work", "/b/work") && !ckgit::sameReportedCheckout("work", "other"),
           "reported checkouts compare by folder name only across privacy modes");
    ckgit::registerCheckout(state_root, "project", "mac-studio", ckgit::encodeCheckoutPath("elsewhere"), true);
    expect(ckgit::loadClientCheckouts(state_root, "mac-studio")[1].reported_path == "elsewhere",
           "an explicit replacement moves the main checkout");
    ckgit::appendStateEvent(state_root, "project-created", "project", "mac-studio");
    ckgit::appendStateEvent(state_root, "checkout-registered", "project", "mac-studio");
    const auto events = ckgit::loadProjectEvents(state_root, "project");
    expect(events.size() == 2 && events.front().kind == "project-created" &&
               events.back().kind == "checkout-registered",
           "strict project events append and load in chronological order");
    bool unsafe_root_rejected = false;
    const auto unsafe_root = directory / "unsafe-state";
    std::filesystem::create_directory(unsafe_root);
    if (chmod(unsafe_root.c_str(), 0755) != 0) {
      throw std::runtime_error("could not make metadata fixture public");
    }
    try {
      static_cast<void>(ckgit::validatedMetadataRoot(unsafe_root));
    } catch (const std::exception&) {
      unsafe_root_rejected = true;
    }
    expect(unsafe_root_rejected, "metadata state root must not expose paths to group or world readers");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

void testClientState() {
  const auto directory = testDirectory();
  try {
    const auto lock_path = directory / "sync.lock";
    auto first = ckgit::SyncLock::tryAcquire(lock_path);
    expect(first.has_value(), "first sync lock acquisition succeeds");
    const auto second = ckgit::SyncLock::tryAcquire(lock_path);
    expect(!second.has_value(), "second sync lock acquisition is refused while the first is held");
    first.reset();
    const auto third = ckgit::SyncLock::tryAcquire(lock_path);
    expect(third.has_value(), "sync lock can be reacquired after release");
    expect(std::filesystem::exists(lock_path), "sync lock file persists so its identity is stable");

    const auto selection = directory / "canonical.ini";
    expect(ckgit::loadCanonicalCheckouts(selection).empty(), "absent selection file means no selections");
    ckgit::saveCanonicalCheckout(selection, "ckmux", "/Volumes/PRO-BLADE/git/ckmux");
    ckgit::saveCanonicalCheckout(selection, "ckvision", "/Volumes/PRO-BLADE/git/ckvision");
    ckgit::saveCanonicalCheckout(selection, "ckmux", "/Users/example/git/ckmux");
    const auto loaded = ckgit::loadCanonicalCheckouts(selection);
    expect(loaded.size() == 2 && loaded.count("ckmux") == 1 && loaded.count("ckvision") == 1 &&
               loaded.at("ckmux") == std::filesystem::path("/Users/example/git/ckmux") &&
               loaded.at("ckvision") == std::filesystem::path("/Volumes/PRO-BLADE/git/ckvision"),
           "canonical selections replace one project and preserve the others");
    bool rejected_relative = false;
    try {
      ckgit::saveCanonicalCheckout(selection, "ckmux", "relative/checkout");
    } catch (const std::exception&) {
      rejected_relative = true;
    }
    expect(rejected_relative, "relative canonical checkout paths are rejected");
    expect(ckgit::loadCanonicalCheckouts(selection).size() == 2,
           "a rejected selection leaves the existing file untouched");
    {
      std::ofstream malformed(directory / "malformed.ini");
      malformed << "ckmux=/Volumes/PRO-BLADE/git/ckmux\n";
    }
    bool rejected_schema = false;
    try {
      static_cast<void>(ckgit::loadCanonicalCheckouts(directory / "malformed.ini"));
    } catch (const std::exception&) {
      rejected_schema = true;
    }
    expect(rejected_schema, "selection file without a leading schema_version is rejected");

    expect(ckgit::looksEphemeralCheckoutPath("/Volumes/PRO-BLADE/tmp/ckmux-v013-gate.Jthl4i"),
           "mktemp-style suffix beneath a scratch root is ephemeral");
    expect(!ckgit::looksEphemeralCheckoutPath("/Volumes/PRO-BLADE/tmp/ckmux"),
           "a scratch parent directory alone does not make a checkout ephemeral");
    expect(ckgit::looksEphemeralCheckoutPath("/Users/example/git/ckmux-v013-gate.Jthl4i"),
           "mktemp-style suffix is ephemeral");
    expect(!ckgit::looksEphemeralCheckoutPath("/Volumes/PRO-BLADE/git/ckmux"), "stable path is not ephemeral");
    expect(!ckgit::looksEphemeralCheckoutPath("/Volumes/PRO-BLADE/git/project.backup"),
           "lowercase dotted suffix is not mistaken for a mktemp suffix");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

void testServerConfig() {
  const auto directory = testDirectory();
  try {
    const auto config_path = directory / "server.ini";
    {
      std::ofstream config(config_path);
      config << "# comment\nschema_version=1\nrepo_root=/srv/ck-git-hosting/repos\n"
             << "control_socket=/run/ck-git-hosting/control.sock\nstate_root=/var/lib/ck-git-hosting/state\n"
             << "hook_directory=/usr/lib/ck-git-hosting/hooks\nhttp_port=8420\nssh_clone_target=ckgit@rpi4\n";
    }
    const auto config = ckgit::loadServerConfig(config_path);
    expect(config.repo_root == std::filesystem::path("/srv/ck-git-hosting/repos") &&
               config.control_socket == std::filesystem::path("/run/ck-git-hosting/control.sock") &&
               config.state_root.has_value() && config.hook_directory.has_value() &&
               config.http_port.has_value() && *config.http_port == 8420 &&
               config.ssh_clone_target == "ckgit@rpi4",
           "server configuration preserves every documented field");
    expectEqual(ckgit::renderServerConfig(config),
                "schema_version=1\nrepo_root=/srv/ck-git-hosting/repos\ncontrol_socket=/run/ck-git-hosting/control.sock\n"
                "state_root=/var/lib/ck-git-hosting/state\nhook_directory=/usr/lib/ck-git-hosting/hooks\nhttp_port=8420\n"
                "ssh_clone_target=ckgit@rpi4\n",
                "server configuration renders in its own key=value form");
    const auto minimal_path = directory / "minimal.ini";
    {
      std::ofstream minimal(minimal_path);
      minimal << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\n";
    }
    const auto minimal = ckgit::loadServerConfig(minimal_path);
    expect(!minimal.state_root.has_value() && !minimal.hook_directory.has_value() && !minimal.http_port.has_value() &&
               !minimal.ssh_clone_target.has_value(),
           "optional server fields stay unset when absent");
    expect(ckgit::renderServerConfig(minimal).find("ssh_clone_target=") == std::string::npos,
           "legacy configurations render without inventing an SSH destination");
    // pages_public_url: an optional public base URL for the dashboard Docs link.
    const auto pages_url_path = directory / "pages-url.ini";
    {
      std::ofstream f(pages_url_path);
      f << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\n"
        << "pages_root=/var/lib/ck-git-hosting/pages\npages_http_port=8421\npages_public_url=https://docs.example.org\n";
    }
    const auto pages_cfg = ckgit::loadServerConfig(pages_url_path);
    expect(pages_cfg.pages_public_url.has_value() && *pages_cfg.pages_public_url == "https://docs.example.org" &&
               ckgit::renderServerConfig(pages_cfg).find("pages_public_url=https://docs.example.org\n") != std::string::npos,
           "pages_public_url round-trips as the public Pages base URL");
    const auto hosts_path = directory / "hosts.ini";
    const auto writeHosts = [&](const std::string& lines) {
      std::ofstream f(hosts_path);
      f << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\n" << lines;
    };
    writeHosts("http_hosts=git.example.org, 10.0.0.4\npages_http_hosts=docs.example.org\n");
    const auto hosts_cfg = ckgit::loadServerConfig(hosts_path);
    expect(hosts_cfg.http_hosts == std::vector<std::string>{"git.example.org", "10.0.0.4"} &&
               hosts_cfg.pages_http_hosts == std::vector<std::string>{"docs.example.org"} &&
               ckgit::renderServerConfig(hosts_cfg).find("\nhttp_hosts=git.example.org,10.0.0.4\n") != std::string::npos &&
               ckgit::renderServerConfig(hosts_cfg).find("\npages_http_hosts=docs.example.org\n") != std::string::npos,
           "http_hosts and pages_http_hosts round-trip");
    for (const std::string bad : {"http_hosts=\n", "http_hosts=https://git.example.org\n", "pages_http_hosts=docs.example.org:443\n"}) {
      writeHosts(bad);
      bool rejected = false;
      try { ckgit::loadServerConfig(hosts_path); } catch (const std::exception&) { rejected = true; }
      expect(rejected, "a host list with a scheme, a port, or nothing in it is rejected");
    }
    for (const auto* bad : {"ftp://x", "rpi4:8421", "http://has space", "https://a<b>", "javascript:alert(1)"}) {
      const auto bad_path = directory / "pages-bad.ini";
      {
        std::ofstream f(bad_path);
        f << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\npages_public_url=" << bad << "\n";
      }
      bool rejected = false;
      try { ckgit::loadServerConfig(bad_path); } catch (const std::exception&) { rejected = true; }
      expect(rejected, "pages_public_url rejects unsafe or non-http(s) values");
    }
    // ci_runner_labels: the primary runner's labels, sorted and deduplicated.
    const auto labels_path = directory / "labels.ini";
    {
      std::ofstream f(labels_path);
      f << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\nci_runner_labels=linux,arm64,linux\n";
    }
    const auto labelled = ckgit::loadServerConfig(labels_path);
    expect(labelled.ci_runner_labels == std::vector<std::string>{"arm64", "linux"} &&
               ckgit::renderServerConfig(labelled).find("ci_runner_labels=arm64,linux\n") != std::string::npos,
           "ci_runner_labels round-trips");
    for (const std::string& bad : {std::string("Linux"), std::string("a b"), std::string("a,,b"), std::string(",a"),
                                  std::string("-x"), std::string(33, 'a')}) {
      {
        std::ofstream f(labels_path);
        f << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\nci_runner_labels=" << bad << "\n";
      }
      bool rejected = false;
      try { ckgit::loadServerConfig(labels_path); } catch (const std::exception&) { rejected = true; }
      expect(rejected, "ci_runner_labels rejects " + bad);
    }
    // ci_host_paths: what build steps may read besides the installed software.
    const auto shared_path = directory / "shared.ini";
    const auto loadShared = [&](const std::string& lines) {
      {
        std::ofstream f(shared_path);
        f << "schema_version=1\nrepo_root=/srv/repos\ncontrol_socket=/run/control.sock\nstate_root=/data/state\n" << lines;
      }
      return ckgit::loadServerConfig(shared_path);
    };
    const auto shared = loadShared("ci_host_paths=/srv/sdk/,/home/tools,/data\n");
    expect(shared.ci_host_paths == std::vector<std::filesystem::path>{"/srv/sdk", "/home/tools", "/data"} &&
               ckgit::renderServerConfig(shared).find("ci_host_paths=/srv/sdk,/home/tools,/data\n") != std::string::npos,
           "ci_host_paths round-trips");
    for (const std::string bad : {"", "/", "tools", "/srv/../root", "/srv/sdk,", "/srv//sdk", "/tmp/x", "/run", "/proc/self", "/mnt/a", "/dev",
                                  "/srv/repos", "/srv/repos/demo.git", "/data/state/secrets"}) {
      bool rejected = false;
      try { loadShared("ci_host_paths=" + bad + "\n"); } catch (const std::exception&) { rejected = true; }
      expect(rejected, "ci_host_paths rejects '" + bad + "'");
    }
    // Every path the file names is one no build step may see.
    const auto places = loadShared(
        "hook_directory=/usr/lib/hooks\nci_build_root=/data/build\nci_cache_root=/data/cache\npages_root=/data/pages\n"
        "backup_root=/backup/nightly\nbackup_copy_to=/backup/second\nbackup_copy_key=/etc/keys/backup\n");
    expect(places.paths == std::vector<std::filesystem::path>{"/srv/repos", "/run/control.sock", "/data/state", "/usr/lib/hooks",
                                                              "/data/build", "/data/cache", "/data/pages", "/backup/nightly",
                                                              "/backup/second", "/etc/keys/backup"},
           "the configuration remembers every place of the server");
    expect(loadShared("backup_root=/backup/nightly\nbackup_copy_to=backup@nas:/volume/ckgit\n").paths.back() == "/backup/nightly",
           "a directory on another machine is no place of this one");
    for (const auto* target : {"ckgit@rpi4", "git_user@git-server", "git.user@git.example.test", "ckgit@192.0.2.1"}) {
      expect(ckgit::isValidSshCloneTarget(target), "safe SSH aliases, DNS names, and IPv4 targets are accepted");
    }
    for (const auto* target : {"", "rpi4", "@rpi4", "ckgit@", "ckgit@@rpi4", "-git@rpi4", "git@-rpi4",
                               "git@host:2222", "ssh://git@host", "git@host/path", "git@host;whoami", "git@$(whoami)",
                               "git@host name", "git@host\nhttp_port=1", "git@host<script>", "git@[::1]"}) {
      expect(!ckgit::isValidSshCloneTarget(target), "ambiguous, option-like, and unsafe SSH targets are rejected");
    }
    expect(ckgit::isValidSshCloneTarget("ckgit@" + std::string(249, 'h')) &&
               !ckgit::isValidSshCloneTarget("ckgit@" + std::string(250, 'h')),
           "advertised SSH target length is bounded");
    const auto reject = [&](const std::string& content, const std::string& message) {
      const auto path = directory / "reject.ini";
      {
        std::ofstream file(path);
        file << content;
      }
      bool rejected = false;
      try {
        static_cast<void>(ckgit::loadServerConfig(path));
      } catch (const std::exception&) {
        rejected = true;
      }
      expect(rejected, message);
    };
    reject("schema_version=1\nrepo_root=relative\ncontrol_socket=/run/x.sock\n", "relative repo_root is rejected");
    reject("schema_version=1\nrepo_root=/srv/x\ncontrol_socket=/run/x.sock\nlisten=0.0.0.0\n", "unknown field is rejected");
    reject("schema_version=1\nrepo_root=/srv/x\ncontrol_socket=/run/x.sock\nhttp_port=70000\n", "out-of-range port is rejected");
    reject("schema_version=1\nrepo_root=/srv/x\nrepo_root=/srv/y\ncontrol_socket=/run/x.sock\n", "duplicate field is rejected");
    reject("schema_version=2\nrepo_root=/srv/x\ncontrol_socket=/run/x.sock\n", "unknown schema is rejected");
    reject("repo_root=/srv/x\ncontrol_socket=/run/x.sock\n", "missing schema is rejected");
    reject("schema_version=1\nrepo_root=/srv/x\ncontrol_socket=/run/x.sock\nssh_clone_target=git@host;whoami\n",
           "configuration rejects shell syntax in an advertised SSH target");
    reject("schema_version=1\nrepo_root=/srv/x\ncontrol_socket=/run/x.sock\nssh_clone_target=git@rpi4\nssh_clone_target=git@other\n",
           "configuration rejects conflicting advertised SSH targets");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

void testAuthorizedKeys() {
  const std::string key_data = "AAAAC3NzaC1lZDI1NTE5AAAAIGb6Gz7pRt8bC1pT3VbwBgV6h4v2HkQx1y7z8Q0m8ZrA";
  const ckgit::ForcedCommandLayout layout{"/usr/bin/ck-git-shell", "/srv/ck-git-hosting/repos",
                                          "/run/ck-git-hosting/control.sock", "/var/lib/ck-git-hosting/state"};
  expectEqual(ckgit::renderAuthorizedKeyLine("mac-studio", "ssh-ed25519 " + key_data + " user@example\n", layout),
              "restrict,command=\"/usr/bin/ck-git-shell --client-id mac-studio --repo-root /srv/ck-git-hosting/repos "
              "--control-socket /run/ck-git-hosting/control.sock --state-root /var/lib/ck-git-hosting/state\" "
              "ssh-ed25519 " + key_data + " mac-studio\n",
              "authorized key line uses the fixed forced command and the client ID as comment");
  const auto reject = [&](const std::string& client, const std::string& key, const ckgit::ForcedCommandLayout& used,
                          const std::string& message) {
    bool rejected = false;
    try {
      static_cast<void>(ckgit::renderAuthorizedKeyLine(client, key, used));
    } catch (const std::exception&) {
      rejected = true;
    }
    expect(rejected, message);
  };
  reject("mac-studio", "ssh-dss " + key_data + "\n", layout, "unsupported key type is rejected");
  reject("mac-studio", "command=\"/bin/sh\" ssh-ed25519 " + key_data + "\n", layout, "option prefix is rejected");
  reject("mac-studio", "ssh-ed25519 not*base64*\n", layout, "malformed key data is rejected");
  reject("mac-studio", "ssh-ed25519 " + key_data + "\nssh-ed25519 " + key_data + "\n", layout,
         "multi-line key file is rejected");
  reject("-mac", "ssh-ed25519 " + key_data + "\n", layout, "option-like client ID is rejected");
  ckgit::ForcedCommandLayout unsafe = layout;
  unsafe.repo_root = "/srv/ck git";
  reject("mac-studio", "ssh-ed25519 " + key_data + "\n", unsafe, "path with whitespace is never embedded");
  unsafe.repo_root = "/srv/x\"y";
  reject("mac-studio", "ssh-ed25519 " + key_data + "\n", unsafe, "path with a quote is never embedded");
}

void testProcessTimeoutKillsTree() {
  // A child that hands its output pipe to a long-lived grandchild must not
  // keep the caller waiting after the timeout: the whole tree is killed.
  const auto started = std::chrono::steady_clock::now();
  const auto result = ckgit::runProcess({"sh", "-c", "sleep 30 & wait"}, std::chrono::milliseconds(300));
  const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started);
  expect(result.timed_out, "process helper reports the timeout");
  expect(elapsed.count() < 5, "process helper returns promptly after killing the child tree");
  const auto quiet = ckgit::runProcess({"sh", "-c", "read line; echo got:$line"}, kHangGuard);
  expect(!quiet.timed_out && quiet.exit_code == 0 && quiet.output == "got:\n",
         "children read end-of-file from /dev/null instead of waiting on the terminal");
  ckgit::ProcessOptions options;
  options.timeout = kHangGuard;
  options.inherit_stderr = true;
  const auto split = ckgit::runProcess(
      {"sh", "-c", "echo out; echo '(expected stderr line from testProcessTimeoutKillsTree)' >&2"}, options);
  expect(split.exit_code == 0 && split.output == "out\n",
         "inherit_stderr captures standard output only");
  ckgit::ProcessOptions leader;
  leader.timeout = std::chrono::seconds(20);
  leader.end_with_leader = true;
  const auto begun = std::chrono::steady_clock::now();
  // What is left holds the pipe open, so the end of the pipe is its end. Its
  // process number would not do: a container may have nobody who collects the
  // processes that have ended, and then the number stays.
  const auto directory = std::filesystem::temp_directory_path() / ("ckgit-left-" + std::to_string(::getpid()));
  std::filesystem::create_directory(directory);
  const auto held = directory / "held";
  expect(::mkfifo(held.c_str(), 0600) == 0, "a named pipe can be made");
  const int pipe = ::open(held.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  const auto left = ckgit::runProcess(
      {"sh", "-c", "exec 3>\"$1\"; echo held >&3; sleep 30 & sleep 31 >/dev/null 2>&1 & exit 3", "sh", held.string()}, leader);
  expect(left.exit_code == 3 && !left.timed_out && std::chrono::steady_clock::now() - begun < std::chrono::seconds(10),
         "end_with_leader does not wait for what the process left running");
  char text[8];
  expect(pipe >= 0 && ::read(pipe, text, sizeof(text)) == 5, "what the process left running held the pipe");
  ssize_t rest = -1;
  for (int tick = 0; tick < 500 && rest != 0; ++tick) {
    rest = ::read(pipe, text, sizeof(text));
    if (rest != 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  expect(rest == 0, "end_with_leader ends what the process left running");
  ::close(pipe);
  std::filesystem::remove_all(directory);
}

void testSshCommandGrammar() {
  std::string reason;
  const auto upload = ckgit::parseSshOriginalCommand("git-upload-pack 'cworks.git'", &reason);
  expect(upload.has_value(), "standard Git upload command is accepted");
  expect(upload.has_value() && upload->kind == ckgit::SshCommandKind::kUploadPack,
         "upload command has the correct kind");
  expect(upload.has_value() && upload->project_name == "cworks", "upload project is derived safely");

  const auto receive = ckgit::parseSshOriginalCommand("git-receive-pack 'cworks.git'", &reason);
  expect(receive.has_value() && receive->kind == ckgit::SshCommandKind::kReceivePack,
         "standard Git receive command is accepted");
  const auto rpc = ckgit::parseSshOriginalCommand("ckgit-rpc 1 list-projects", &reason);
  expect(rpc.has_value() && rpc->kind == ckgit::SshCommandKind::kRpc &&
             rpc->rpc_operation == "list-projects",
         "documented version-1 RPC is accepted");
  const auto refs = ckgit::parseSshOriginalCommand("ckgit-rpc 1 refs cworks", &reason);
  expect(refs.has_value() && refs->kind == ckgit::SshCommandKind::kRpc &&
             refs->rpc_operation == "refs" && refs->rpc_arguments == std::vector<std::string>{"cworks"},
         "project ref RPC is accepted with a validated project name");
  const auto create = ckgit::parseSshOriginalCommand("ckgit-rpc 1 create new-project main", &reason);
  expect(create.has_value() && create->rpc_operation == "create" &&
             create->rpc_arguments == std::vector<std::string>{"new-project", "main"},
         "project create RPC is accepted with validated inputs");
  const auto registration = ckgit::parseSshOriginalCommand(
      "ckgit-rpc 1 register cworks 776f726b", &reason);
  expect(registration.has_value() && registration->rpc_operation == "register" &&
             registration->rpc_arguments == std::vector<std::string>{"cworks", "776f726b"},
         "checkout registration RPC accepts a validated encoded path");

  const auto checkouts = ckgit::parseSshOriginalCommand("ckgit-rpc 1 checkouts", &reason);
  expect(checkouts.has_value() && checkouts->rpc_operation == "checkouts" && checkouts->rpc_arguments.empty(),
         "checkout listing RPC is accepted without arguments");
  const auto version = ckgit::parseSshOriginalCommand("ckgit-rpc 1 version", &reason);
  expect(version.has_value() && version->rpc_operation == "version" && version->rpc_arguments.empty(),
         "version RPC is accepted without arguments");
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 1 version cworks", &reason).has_value(),
         "version RPC rejects an argument");
  const auto versions = ckgit::parseSshOriginalCommand("ckgit-rpc 1 versions", &reason);
  expect(versions.has_value() && versions->rpc_operation == "versions" && versions->rpc_arguments.empty(),
         "versions RPC is accepted without arguments");
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 1 versions cworks", &reason).has_value(),
         "versions RPC rejects an argument");
  const auto replacement = ckgit::parseSshOriginalCommand("ckgit-rpc 1 replace-checkout cworks 776f726b", &reason);
  expect(replacement.has_value() && replacement->rpc_operation == "replace-checkout" &&
             replacement->rpc_arguments == std::vector<std::string>{"cworks", "776f726b"},
         "checkout replacement RPC accepts a validated encoded path");
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 1 checkouts cworks", &reason).has_value(),
         "checkout listing RPC rejects an argument");
  expect(!ckgit::parseSshOriginalCommand("git-upload-pack cworks.git", &reason).has_value(),
         "unquoted repository argument is rejected");
  expect(!ckgit::parseSshOriginalCommand("git-upload-pack '../cworks.git'", &reason).has_value(),
         "traversal repository argument is rejected");
  expect(!ckgit::parseSshOriginalCommand("git-upload-pack 'cworks.git'; id", &reason).has_value(),
         "shell metacharacters are rejected");
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 2 ping", &reason).has_value(),
         "unknown RPC major version is rejected");
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 1 refs ../cworks", &reason).has_value(),
         "ref RPC rejects traversal project arguments");
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 1 create cworks ../main", &reason).has_value(),
         "create RPC rejects an unsafe branch");
  const auto default_branch = ckgit::parseSshOriginalCommand("ckgit-rpc 1 default-branch cworks", &reason);
  expect(default_branch.has_value() && default_branch->rpc_operation == "default-branch" &&
             default_branch->rpc_arguments == std::vector<std::string>{"cworks"},
         "default-branch RPC is accepted with a project");
  const auto set_default = ckgit::parseSshOriginalCommand("ckgit-rpc 1 set-default-branch cworks develop", &reason);
  expect(set_default.has_value() && set_default->rpc_operation == "set-default-branch" &&
             set_default->rpc_arguments == std::vector<std::string>{"cworks", "develop"},
         "set-default-branch RPC is accepted with a project and branch");
  const auto slash_create = ckgit::parseSshOriginalCommand("ckgit-rpc 1 create cworks feature/foo", &reason);
  expect(slash_create.has_value() && slash_create->rpc_operation == "create" &&
             slash_create->rpc_arguments == std::vector<std::string>{"cworks", "feature/foo"},
         "create RPC accepts a slash-bearing branch name");
  const auto slash_default =
      ckgit::parseSshOriginalCommand("ckgit-rpc 1 set-default-branch cworks release/v1.0", &reason);
  expect(slash_default.has_value() && slash_default->rpc_operation == "set-default-branch" &&
             slash_default->rpc_arguments == std::vector<std::string>{"cworks", "release/v1.0"},
         "set-default-branch RPC accepts a slash-bearing branch name");
  for (const std::string rejected : {"ckgit-rpc 1 default-branch", "ckgit-rpc 1 default-branch cworks main",
                                     "ckgit-rpc 1 set-default-branch cworks", "ckgit-rpc 1 set-default-branch cworks ../main",
                                     "ckgit-rpc 1 set-default-branch cworks -main",
                                     "ckgit-rpc 1 set-default-branch cworks /main",
                                     "ckgit-rpc 1 set-default-branch cworks main/",
                                     "ckgit-rpc 1 set-default-branch cworks feature//foo",
                                     "ckgit-rpc 1 set-default-branch cworks main extra",
                                     "ckgit-rpc 1 set-default-branch ../cworks main",
                                     "ckgit-rpc 1 refs a/b"}) {
    expect(!ckgit::parseSshOriginalCommand(rejected, &reason).has_value(), "SSH layer rejects: " + rejected);
  }
  expect(!ckgit::parseSshOriginalCommand("ckgit-rpc 1 register cworks not-hex", &reason).has_value(),
         "registration RPC rejects unsafe metadata tokens");
  expect(!ckgit::parseSshOriginalCommand("sh -c id", &reason).has_value(),
         "arbitrary commands are rejected");

  // The CI operations behind `ckgit ci`, each with its exact argument shape.
  const std::string run = "00000000001727000000-abcd1234";
  const auto overview = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-overview", &reason);
  expect(overview.has_value() && overview->rpc_operation == "ci-overview" && overview->rpc_arguments.empty(),
         "ci-overview RPC is accepted without arguments");
  const auto ci_status = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-status cworks", &reason);
  expect(ci_status.has_value() && ci_status->rpc_arguments == std::vector<std::string>{"cworks"},
         "ci-status RPC is accepted with a project");
  const auto ci_run = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-run cworks " + run, &reason);
  expect(ci_run.has_value() && ci_run->rpc_arguments == std::vector<std::string>{"cworks", run},
         "ci-run RPC is accepted with a project and run id");
  const auto ci_placement = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-placement cworks " + run, &reason);
  expect(ci_placement.has_value() && ci_placement->rpc_operation == "ci-placement" &&
             ci_placement->rpc_arguments == std::vector<std::string>{"cworks", run},
         "ci-placement RPC is accepted with a project and run id");
  const auto ci_info = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-run-info cworks " + run, &reason);
  expect(ci_info.has_value() && ci_info->rpc_arguments == std::vector<std::string>{"cworks", run},
         "ci-run-info RPC is accepted with a project and run id");
  const auto ci_status_info = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-status-info cworks", &reason);
  expect(ci_status_info.has_value() && ci_status_info->rpc_arguments == std::vector<std::string>{"cworks"},
         "ci-status-info RPC is accepted with a project");
  const auto ci_cancel = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-cancel cworks " + run, &reason);
  expect(ci_cancel.has_value() && ci_cancel->rpc_operation == "ci-cancel",
         "ci-cancel RPC is accepted with a project and run id");
  const auto ci_log = ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-log cworks " + run + " 3 18446744073709551615",
                                                     &reason);
  expect(ci_log.has_value() &&
             ci_log->rpc_arguments == std::vector<std::string>{"cworks", run, "3", "18446744073709551615"},
         "ci-log RPC is accepted with a step index and the largest byte offset");
  expect(ckgit::parseSshOriginalCommand("ckgit-rpc 1 ci-log cworks " + run + " 4096 0", &reason).has_value(),
         "ci-log accepts the largest step index");
  const std::vector<std::string> rejected_commands{
           "ckgit-rpc 1 ci-overview cworks",
           "ckgit-rpc 1 ci-status",
           "ckgit-rpc 1 ci-status cworks extra",
           "ckgit-rpc 1 ci-status ../cworks",
           "ckgit-rpc 1 ci-run-info cworks",
           "ckgit-rpc 1 ci-status-info cworks " + run,
           "ckgit-rpc 1 ci-run cworks",
           "ckgit-rpc 1 ci-run cworks run/../x",
           "ckgit-rpc 1 ci-run cworks " + run + " extra",
           "ckgit-rpc 1 ci-placement cworks",
           "ckgit-rpc 1 ci-placement cworks " + run + " extra",
           "ckgit-rpc 1 ci-placement ../cworks " + run,
           "ckgit-rpc 1 ci-cancel cworks " + std::string(65, 'a'),
           "ckgit-rpc 1 ci-log cworks " + run + " 1",
           "ckgit-rpc 1 ci-log cworks " + run + " 1 0 extra",
           "ckgit-rpc 1 ci-log cworks " + run + " 4097 0",
           "ckgit-rpc 1 ci-log cworks " + run + " 01 0",
           "ckgit-rpc 1 ci-log cworks " + run + " -1 0",
           "ckgit-rpc 1 ci-log cworks " + run + " 1 18446744073709551616",
           "ckgit-rpc 1 ci-log cworks " + run + " 1 007",
           "ckgit-rpc 1 ci-log cworks " + run + " 1 '0'",
           "ckgit-rpc 1 cancel cworks " + run,
           "ckgit-rpc 1 ci-enable cworks",
           "ckgit-rpc 1 ci-log cworks " + run + " 1 0 0 0",
  };
  for (const auto& rejected : rejected_commands) {
    expect(!ckgit::parseSshOriginalCommand(rejected, &reason).has_value(), "SSH layer rejects: " + rejected);
  }
}

// The daemon's request parser and the forwarding client apply the same
// operation table as the SSH dispatcher, each with its own framing checks.
void testControlRequestGrammar() {
  const std::string run = "00000000001727000000-abcd1234";
  const auto parsed = ckgit::parseControlRequest("CKGIT-CONTROL/1 mac-studio ci-log cworks " + run + " 2 4096\n");
  expect(parsed.has_value() && parsed->client_id == "mac-studio" && parsed->operation == "ci-log" &&
             parsed->arguments == std::vector<std::string>{"cworks", run, "2", "4096"},
         "daemon accepts a four-argument ci-log request");
  const auto ping = ckgit::parseControlRequest("CKGIT-CONTROL/1 mac-studio ping\n");
  expect(ping.has_value() && ping->arguments.empty(), "daemon accepts an argument-less request");
  const auto set_default = ckgit::parseControlRequest("CKGIT-CONTROL/1 mac-studio set-default-branch cworks develop\n");
  expect(set_default.has_value() && set_default->operation == "set-default-branch" &&
             set_default->arguments == std::vector<std::string>{"cworks", "develop"},
         "daemon accepts a set-default-branch request");
  const std::vector<std::string> rejected_requests{
           std::string("CKGIT-CONTROL/1 mac-studio default-branch\n"),
           std::string("CKGIT-CONTROL/1 mac-studio default-branch cworks extra\n"),
           std::string("CKGIT-CONTROL/1 mac-studio set-default-branch cworks\n"),
           std::string("CKGIT-CONTROL/1 mac-studio set-default-branch cworks bad..branch\n"),
           std::string("CKGIT-CONTROL/1 mac-studio set-default-branch cworks main extra\n"),
           std::string("CKGIT-CONTROL/1 mac-studio ci-log cworks ") + run + " 2 4096 extra\n",
           std::string("CKGIT-CONTROL/1 mac-studio ci-log cworks ") + run + " 2\n",
           std::string("CKGIT-CONTROL/1 mac-studio ci-cancel cworks bad/id\n"),
           std::string("CKGIT-CONTROL/1 mac-studio ci-status\n"),
           std::string("CKGIT-CONTROL/1 mac-studio cancel cworks ") + run + "\n",
           std::string("CKGIT-CONTROL/1 mac-studio ci-overview extra\n"),
           std::string("CKGIT-CONTROL/1 mac-studio  ping\n"),
           std::string("CKGIT-CONTROL/1 mac-studio ping \n"),
           std::string("CKGIT-CONTROL/1 mac-studio ping"),
           std::string("CKGIT-CONTROL/1 mac-studio ping\nping\n"),
           std::string("CKGIT-CONTROL/1 -bad ping\n"),
           std::string("CKGIT-CONTROL/2 mac-studio ping\n"),
           std::string("CKGIT-CONTROL/1 mac-studio ci-status cw\x01rks\n"),
           std::string("CKGIT-CONTROL/1 mac-studio ci-status ") + std::string(800, 'a') + "\n",
  };
  for (const auto& rejected : rejected_requests) {
    expect(!ckgit::parseControlRequest(rejected).has_value(), "daemon rejects: " + rejected);
  }
  const auto refuses = [](const std::string& operation, const std::vector<std::string>& arguments) {
    try {
      ckgit::forwardControlRpc("/nonexistent/control.sock", "mac-studio", operation, arguments, nullptr);
    } catch (const std::invalid_argument&) {
      return true;
    } catch (const std::exception&) {
      return false;
    }
    return false;
  };
  expect(refuses("ci-log", {"cworks", run, "1"}), "forwarding client refuses a short ci-log request");
  expect(refuses("ci-cancel", {"cworks", "bad/id"}), "forwarding client refuses an unsafe run id");
  expect(refuses("cancel", {"cworks", run}), "forwarding client refuses an undocumented operation");
  expect(refuses("ci-status", {}), "forwarding client refuses a missing project");
  expect(refuses("set-default-branch", {"cworks", "bad..branch"}), "forwarding client refuses an invalid branch");
  expect(refuses("default-branch", {}), "forwarding client refuses a default-branch request without a project");
  expect(!refuses("ci-log", {"cworks", run, "1", "0"}),
         "forwarding client accepts a valid request and fails only on the transport");
}

// Hex text fields and object ids, shared by the CI store and its control
// responses.
void testTextEncoding() {
  expectEqual(ckgit::hexEncode(std::string("a\n\xff", 3)), "610aff", "hex encoding is lowercase, two digits per byte");
  const auto decoded = ckgit::hexDecode("610aff", 3);
  expect(decoded.has_value() && *decoded == std::string("a\n\xff", 3), "hex decoding inverts the encoding");
  expect(!ckgit::hexDecode("610AFF", 3).has_value(), "hex decoding rejects uppercase digits");
  expect(!ckgit::hexDecode("610", 3).has_value(), "hex decoding rejects an odd length");
  expect(!ckgit::hexDecode("610aff", 2).has_value(), "hex decoding enforces its byte bound");
  expect(ckgit::isValidObjectId(std::string(40, 'a')) && ckgit::isValidObjectId(std::string(64, '0')),
         "SHA-1 and SHA-256 object ids are valid");
  expect(!ckgit::isValidObjectId(std::string(40, 'A')) && !ckgit::isValidObjectId(std::string(41, 'a')),
         "uppercase or odd-length object ids are rejected");
  expect(ckgit::isValidSha256Hex(std::string(64, 'f')) && !ckgit::isValidSha256Hex(std::string(40, 'f')),
         "a sha256 digest has exactly 64 hex digits");
}

void testBareRepositoryCreation() {
  const auto directory = testDirectory();
  try {
    const auto root = directory / "repo-root";
    std::filesystem::create_directories(root);
    const auto dry_run = ckgit::createBareRepository(root, "preview", "main", true);
    expect(dry_run == root / "preview.git", "dry run returns the planned bare path");
    expect(!std::filesystem::exists(dry_run), "dry run does not create a repository");

    const auto repository = ckgit::createBareRepository(root, "cworks", "main");
    expect(std::filesystem::is_directory(repository), "bare repository is created");
    const auto deny_deletes = ckgit::runProcess(
        {"git", "--git-dir", repository.string(), "config", "--get", "receive.denyDeletes"});
    expect(deny_deletes.exit_code == 0 && deny_deletes.output == "true\n",
           "new bare repository denies ref deletion");
    const auto deny_non_fast_forwards = ckgit::runProcess(
        {"git", "--git-dir", repository.string(), "config", "--get", "receive.denyNonFastForwards"});
    expect(deny_non_fast_forwards.exit_code == 0 && deny_non_fast_forwards.output == "true\n",
           "new bare repository denies non-fast-forward updates");
    bool duplicate_rejected = false;
    try {
      static_cast<void>(ckgit::createBareRepository(root, "cworks", "main"));
    } catch (const std::exception&) {
      duplicate_rejected = true;
    }
    expect(duplicate_rejected, "existing repository is never overwritten");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

// The shared core of `ckgit default-branch` (via the daemon) and
// `ckgit-admin default-branch`: read HEAD, and point it only at a branch that
// exists, under the repository lifecycle lock.
void testDefaultBranch() {
  const auto directory = testDirectory();
  try {
    const auto root = directory / "repo-root";
    std::filesystem::create_directories(root);
    const auto repository = ckgit::createBareRepository(root, "cworks", "main");
    const auto head = [&]() {
      return ckgit::runProcess({"git", "--git-dir", repository.string(), "symbolic-ref", "HEAD"}).output;
    };
    const auto unborn = ckgit::readDefaultBranch(root, "cworks");
    expect(unborn.branch == std::optional<std::string>("main") && !unborn.exists,
           "a new project's default branch is reported as unborn");

    const auto work = directory / "work";
    const auto git = [&](const std::vector<std::string>& arguments) {
      std::vector<std::string> command{"git", "-C", work.string(), "-c", "user.name=Tests",
                                       "-c", "user.email=tests@example.test"};
      command.insert(command.end(), arguments.begin(), arguments.end());
      const auto result = ckgit::runProcess(command, ckgit::kProcessTimeout);
      if (result.exit_code != 0) throw std::runtime_error("git failed: " + result.output);
    };
    std::filesystem::create_directories(work);
    git({"init", "-q", "--initial-branch=main"});
    git({"commit", "-q", "--allow-empty", "-m", "initial"});
    git({"push", "-q", repository.string(), "HEAD:refs/heads/main", "HEAD:refs/heads/develop"});

    const auto present = ckgit::readDefaultBranch(root, "cworks");
    expect(present.branch == std::optional<std::string>("main") && present.exists,
           "the default branch is reported as present once it has a commit");

    const auto expectRefusal = [&](const std::string& project, const std::string& branch, const std::string& code,
                                   const std::string& message) {
      try {
        static_cast<void>(ckgit::setDefaultBranch(root, project, branch));
      } catch (const ckgit::DefaultBranchError& error) {
        expect(error.code() == code, message + " (code " + error.code() + ")");
        return;
      } catch (const std::exception&) {
      }
      expect(false, message);
    };
    expectRefusal("cworks", "missing", "nobranch", "a branch that does not exist is refused");
    expectRefusal("absent", "main", "noproject", "an unknown project is refused");
    bool invalid_refused = false;
    try {
      static_cast<void>(ckgit::setDefaultBranch(root, "cworks", "bad..branch"));
    } catch (const std::invalid_argument&) {
      invalid_refused = true;
    }
    expect(invalid_refused, "an invalid branch name is refused");
    expectEqual(head(), "refs/heads/main\n", "refused changes leave HEAD alone");
    bool unknown_read_refused = false;
    try {
      static_cast<void>(ckgit::readDefaultBranch(root, "absent"));
    } catch (const ckgit::DefaultBranchError& error) {
      unknown_read_refused = error.code() == "noproject";
    }
    expect(unknown_read_refused, "reading an unknown project's default branch is refused");

    const auto preview = ckgit::setDefaultBranch(root, "cworks", "develop", true);
    expect(preview.changed && preview.previous == std::optional<std::string>("main"),
           "a dry run reports the planned change");
    expectEqual(head(), "refs/heads/main\n", "a dry run leaves HEAD alone");

    const auto change = ckgit::setDefaultBranch(root, "cworks", "develop");
    expect(change.changed && change.previous == std::optional<std::string>("main"),
           "an existing branch becomes the default branch");
    expectEqual(head(), "refs/heads/develop\n", "HEAD names the new default branch");
    const auto after = ckgit::readDefaultBranch(root, "cworks");
    expect(after.branch == std::optional<std::string>("develop") && after.exists,
           "the new default branch is read back");
    const auto again = ckgit::setDefaultBranch(root, "cworks", "develop");
    expect(!again.changed && again.previous == std::optional<std::string>("develop"),
           "selecting the current default branch changes nothing");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

void testDiscoveryAndAudit() {
  const auto directory = testDirectory();
  try {
    const auto outer = directory / "outer";
    const auto nested = outer / "nested";
    const auto linked = directory / "linked-worktree";
    runGit(outer.parent_path(), {"init", "outer"});
    runGit(nested.parent_path(), {"init", "nested"});
    runGit(outer, {"config", "user.email", "tests@example.test"});
    runGit(outer, {"config", "user.name", "Tests"});
    {
      std::ofstream file(outer / "tracked.txt");
      file << "one\n";
    }
    runGit(outer, {"add", "tracked.txt"});
    runGit(outer, {"commit", "-m", "initial"});
    runGit(outer, {"remote", "add", "ckgit", "git@rpi4:outer.git"});
    runGit(outer, {"worktree", "add", "--detach", linked.string()});
    {
      std::ofstream file(outer / "dirty.txt");
      file << "not committed\n";
    }

    // Debris: a .git directory holding only a file-monitor socket is ignored,
    // and a stale one inside a real tree must not masquerade as a checkout.
    std::filesystem::create_directories(outer / "stale" / ".git");
    {
      std::ofstream leftover(outer / "stale" / ".git" / "fsmonitor--daemon.ipc");
      leftover << "";
    }
    const auto discovered = ckgit::discoverWorkingTrees({directory});
    expect(discovered.warnings.empty(), "fixture has no discovery warnings");
    expect(discovered.repositories.size() == 3,
           "nested repositories and linked worktrees are found and .git debris is ignored");
    bool stale_rejected = false;
    try {
      static_cast<void>(ckgit::inspectDiscoveredRepository(outer / "stale"));
    } catch (const std::exception&) {
      stale_rejected = true;
    }
    expect(stale_rejected, "a stale .git inside a repository is not reported as a second checkout");
    expect(ckgit::inspectRepository(outer / "stale").path == outer,
           "plain inspection still resolves a nested path to its tree root like Git does");
    if (geteuid() != 0) {
      const auto locked = directory / "locked-root";
      std::filesystem::create_directory(locked);
      // Held open before the lockdown so the restore below can go through
      // this already-resolved descriptor: some FUSE-backed mounts (observed
      // with virtiofs) deny a *fresh* path-based stat/access/chmod against a
      // mode-000 directory even to its owner, which both breaks a
      // path-based restore and can make the scan below report the root as
      // unavailable rather than unreadable -- on such a mount neither a
      // fresh stat() nor even access(F_OK) can tell "unreadable" apart from
      // "doesn't exist", so either wording is accepted here; both mean the
      // scan root could not be used, unlike an ordinary empty directory.
      const int locked_descriptor = open(locked.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (chmod(locked.c_str(), 0000) == 0) {
        const auto unreadable = ckgit::discoverWorkingTrees({locked});
        expect(unreadable.repositories.empty() && unreadable.warnings.size() == 1 &&
                   (unreadable.warnings.front().rfind("unreadable scan root", 0) == 0 ||
                    unreadable.warnings.front().rfind("unavailable scan root", 0) == 0),
               "an unreadable scan root is reported instead of looking empty");
        if (locked_descriptor >= 0) {
          fchmod(locked_descriptor, 0700);
        } else {
          chmod(locked.c_str(), 0700);
        }
      }
      if (locked_descriptor >= 0) close(locked_descriptor);
    }
    const auto excluded = ckgit::discoverWorkingTrees({directory}, {"*nested*"});
    expect(excluded.repositories.size() == 2, "configured exclusions suppress matching subtrees");
    const auto audit = ckgit::inspectRepository(outer);
    expect(!audit.linked_worktree, "main working tree is not a linked worktree");
    expect(ckgit::inspectRepository(linked).linked_worktree, "linked worktree is recognized from its .git file");
    expect(!audit.current_branch.empty(), "current branch is recorded");
    expect(audit.changed_entries >= 1, "untracked file is counted without reading content");
    expect(audit.branches.size() == 1, "branch tips are recorded");
    expect(audit.remotes.size() == 1, "remote is recorded");
    expectEqual(audit.remotes.front().display_url, "git@rpi4:outer.git", "remote is safe to display");
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

void testRuntimeStatus() {
  const auto directory = testDirectory();
  const auto state = directory / "state";
  // A missing runtime directory never throws and yields nothing.
  expect(ckgit::readRuntimeComponents(state).empty(), "missing runtime dir yields no components");

  ckgit::recordRuntimeComponent(state, "ck-pagesd", "1.2.3+gabc");
  ckgit::recordRuntimeComponent(state, "ck-git-hostingd", "1.2.3+gabc");
  auto components = ckgit::readRuntimeComponents(state);
  expect(components.size() == 2, "both recorded components are read back");
  // Suite order: hosting is listed before pages whatever the write order.
  expect(components[0].name == "ck-git-hostingd" && components[1].name == "ck-pagesd",
         "components are returned in suite order");
  expect(components[0].version == "1.2.3+gabc", "the recorded version round-trips");
  expect(components[0].pid == static_cast<long>(::getpid()) && components[0].running,
         "the recording process reads back as running");
  expect(components[0].started_epoch_seconds > 0, "a start time is recorded");

  // A value carrying a newline, space, or markup cannot reach the line protocol
  // or the page: only safe token characters survive.
  ckgit::recordRuntimeComponent(state, "ck-ci-runnerd", "1.0\n<b> drop");
  for (const auto& component : ckgit::readRuntimeComponents(state)) {
    if (component.name == "ck-ci-runnerd") {
      expect(!component.version.empty() && component.version.find_first_of("\n <>") == std::string::npos,
             "an unsafe recorded version is stripped to safe characters");
    }
  }

  // A stale file whose pid is dead reads as not running, flagging a service
  // left on an older build by an install that did not restart it.
  std::ofstream(state / "runtime" / "ck-old.txt") << "version=0.0.1\npid=2147483646\nstarted=1700000000\n";
  bool saw_stale = false;
  for (const auto& component : ckgit::readRuntimeComponents(state)) {
    if (component.name == "ck-old") {
      saw_stale = true;
      expect(!component.running, "a dead recorded pid reads as not running");
    }
  }
  expect(saw_stale, "a hand-written component file is read");

  std::error_code error;
  std::filesystem::remove_all(directory, error);
}

// WP2 (D2): a self-contained TCP loopback round trip, used as a `ckgit
// ci.yml` step inside the CI sandbox (see testLoopbackInsideSandbox in
// ci_runner_tests.cpp) to prove a step can reach 127.0.0.1 there, without
// pulling in nc or any other external tool the runner's scrubbed PATH may not
// have. Listens on an ephemeral loopback port, connects to itself, and
// exchanges one byte. Returns 0 on success, 1 on any failure, printing
// nothing on success so a passing step's log stays quiet.
int runLoopbackProbe() {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) return 1;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;  // ask the kernel for any free port
  if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(listener);
    return 1;
  }
  if (::listen(listener, 1) != 0) {
    ::close(listener);
    return 1;
  }
  socklen_t address_len = sizeof(address);
  if (::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_len) != 0) {
    ::close(listener);
    return 1;
  }
  const int client = ::socket(AF_INET, SOCK_STREAM, 0);
  if (client < 0) {
    ::close(listener);
    return 1;
  }
  if (::connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(client);
    ::close(listener);
    return 1;
  }
  const int accepted = ::accept(listener, nullptr, nullptr);
  if (accepted < 0) {
    ::close(client);
    ::close(listener);
    return 1;
  }
  const char sent = 'x';
  bool ok = ::send(client, &sent, 1, 0) == 1;
  char received = 0;
  ok = ok && ::recv(accepted, &received, 1, 0) == 1 && received == sent;
  ::close(accepted);
  ::close(client);
  ::close(listener);
  return ok ? 0 : 1;
}

}  // namespace

void testAuthorizedKeyInstallation();
void testProjectIndex();
void testRouterMarkdown();
void testMarkdownExtensions();
void testHighlight();
void testMath();
void testMarkdownFeatures();
void testMarkdownSyntax();
void testMarkdownPages();
void testEmoji();
void testDocsI18n();
void testDocsSite();
void testDocsFeatures();
void testDocsFiles();
void testDocsMarkdownVersion();
void testDocsOutput();
void testDocsSearch();
void testDocsLinks();
void testDocsPages();
void testV1Compatibility();
void testStateDamage();
void testServerDoctor();
void testBackups();
void testBackupClock();
void testLostProjects();
void testRestore();
void testDeletion();
void testDashboard();
void testHttpConnection();
void testHttpGuard();
void testWebBrowse();
void testWebHistory();
void testWebProjects();
void testBulkPublishDiscovery();
void testCliHelp();
void testClientManagement();
void testCheckoutReports();
void testSetupConfig();
void testYamlSubset();
void testCiWorkflow();
void testCiDependencyLock();
void testCiDependencyStore();
void testCiDependencyCommit();
void testCiProvisionedInventory();
void testCiVmProtocol();
void testCiStore();
void testCiRunner();
void testCiStep();
void testCiSchedule();
void testCiJobPolicy();
int runCiHostileStep(int argc, char** argv);
void testCiDistributed();
void testCiLifecycle();
void testCiRerun();
void testCiWait();
void testCiArtifactFetch();
void testCiWeb();
void testCiManual();
void testCiActions();
void testCiControl();
void testPagesStore();
void testMirror();
void testOutbox();
void testNotify();
int testRecovery();

int main(int argc, char** argv) {
  // A hidden mode, not one of the assertion suites below: run as a CI step's
  // argv (see WP2/D2) rather than as the whole test binary, so exercising it
  // inside the sandbox costs one TCP round trip, not the full suite.
  if (argc > 1 && std::string(argv[1]) == "--loopback-probe") {
    return runLoopbackProbe();
  }
  if (argc > 1 && (std::string(argv[1]) == "--ci-hostile-step" || std::string(argv[1]) == "--ci-curious-step")) return runCiHostileStep(argc, argv);
  if (argc > 1 && std::string(argv[1]) == "--ci-step-only") {
    try { testCiStep(); testCiSchedule(); testCiJobPolicy(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    std::cout << "ci step tests passed\n"; return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "--ci-distributed-only") {
    try { testCiDistributed(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--mirror-only") {
    try { testMirror(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--outbox-only") {
    try { testOutbox(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--notify-only") {
    try { testNotify(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--ci-lifecycle-only") {
    for (void (*const group)() : {testCiStore, testCiLifecycle, testCiRerun, testCiWait, testCiArtifactFetch}) {
      try { group(); }
      catch (const std::exception& error) { std::cerr << error.what() << '\n'; ++failures; }
    }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--ci-manual-only") {
    try { testCiManual(); testCiActions(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--ci-dependency-only") {
    try { testCiDependencyLock(); testCiDependencyStore(); testCiDependencyCommit(); testCiProvisionedInventory(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--docs-only") {
    bool failed = false;
    for (const auto suite : {testMarkdownFeatures, testMarkdownSyntax, testMarkdownPages, testDocsI18n, testDocsSite, testDocsFeatures,
                             testDocsFiles, testDocsMarkdownVersion, testDocsOutput, testDocsSearch, testDocsLinks, testDocsPages}) {
      try { suite(); }
      catch (const std::exception& error) { std::cerr << error.what() << '\n'; failed = true; }
    }
    return failures == 0 && !failed ? 0 : 1;
  }
  if (argc > 1 && std::string(argv[1]) == "--storage-only") {
    try { testDeletion(); testStateDamage(); testServerDoctor(); testBackups(); testBackupClock(); testLostProjects(); testRestore(); failures += testRecovery(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return failures == 0 ? 0 : 1;
  }
  try {
    testProjectIndex();
    testRouterMarkdown();
    testMarkdownExtensions();
    testHighlight();
    testMath();
    testMarkdownFeatures();
    testMarkdownSyntax();
    testMarkdownPages();
    testEmoji();
    testDocsI18n();
    testDocsSite();
    testDocsFeatures();
    testDocsFiles();
    testDocsMarkdownVersion();
    testDocsOutput();
    testDocsSearch();
    testDocsLinks();
    testDocsPages();
    testDeletion();
    testHttpConnection();
    testHttpGuard();
    testDashboard();
    testWebBrowse();
    testWebHistory();
    testWebProjects();
    testBulkPublishDiscovery();
    testCliHelp();
    testClientManagement();
    testCheckoutReports();
    testSetupConfig();
    testYamlSubset();
    testCiWorkflow();
    testCiDependencyLock();
    testCiDependencyStore();
    testCiDependencyCommit();
    testCiProvisionedInventory();
    testCiVmProtocol();
    testCiStore();
    testCiStep();
    testCiSchedule();
    testCiJobPolicy();
    testCiRunner();
    testCiDistributed();
    testCiLifecycle();
    testCiRerun();
    testCiWait();
    testCiArtifactFetch();
    testCiWeb();
    testCiManual();
    testCiActions();
    testPagesStore();
    testMirror();
    testOutbox();
    testNotify();
    failures += testRecovery();
    testValidation();
    testRemoteUrls();
    testClientConfig();
    testRefStatus();
    testWebRenderer();
    testHttpRequestParser();
    testCheckoutMetadata();
    testClientState();
    testServerConfig();
    testAuthorizedKeys();
    testAuthorizedKeyInstallation();
    testProcessTimeoutKillsTree();
    testRuntimeStatus();
    testSshCommandGrammar();
    testControlRequestGrammar();
    testTextEncoding();
    testCiControl();
    testBareRepositoryCreation();
    testDefaultBranch();
    testDiscoveryAndAudit();
    testV1Compatibility();
    testStateDamage();
    testServerDoctor();
    testBackups();
    testBackupClock();
    testLostProjects();
    testRestore();
  } catch (const std::exception& error) {
    ++failures;
    std::cerr << "FAIL: unexpected exception: " << error.what() << "\n";
  }
  if (failures != 0) {
    std::cerr << failures << " test assertion(s) failed\n";
    return 1;
  }
  std::cout << "all unit tests passed\n";
  return 0;
}
