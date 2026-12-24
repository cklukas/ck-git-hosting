// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_output.hpp"

#include <algorithm>
#include <optional>

#include <sys/stat.h>

#include "ckgit/client_state.hpp"
#include "docs_test_support.hpp"

using namespace docs_test;

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("docs output: " + message);
}

using Files = std::vector<std::pair<std::string, std::string>>;

// One build of these files; what it left in place.
std::vector<std::string> put(const fs::path& out, const Files& files, bool clean = true) {
  ckgit::DocsOutput output(out, clean);
  for (const auto& [path, content] : files) output.write(path, content);
  output.commit("test", files.size());
  return output.kept();
}

std::vector<std::string> listing(const fs::path& directory) {
  std::vector<std::string> names;
  for (const auto& entry : fs::recursive_directory_iterator(directory)) {
    names.push_back(entry.path().lexically_relative(directory).generic_string() + (entry.is_directory() ? "/" : ""));
  }
  std::sort(names.begin(), names.end());
  return names;
}

bool alone(const fs::path& out) {
  for (const auto& entry : fs::directory_iterator(out.parent_path())) {
    if (entry.path().filename().string().starts_with(out.filename().string() + ".tmp-")) return false;
  }
  return true;
}

void testReplacesOnlyItsFiles() {
  Scratch scratch;
  const auto out = scratch.root / "deep/er/site";  // parents are made
  // The permissions are the user's choice, and this one lets others read. A
  // service, such as a CI runner, starts the tests with a stricter one.
  const ::mode_t mask = ::umask(0022);
  put(out, {{"index.html", "1"}, {"a/b.html", "1"}, {"old/c.html", "1"}}, false);
  ::umask(mask);
  require(listing(out) == std::vector<std::string>({".ckdocs", "a/", "a/b.html", "index.html", "old/", "old/c.html"}) && alone(out), "a first build");
  require((fs::status(out).permissions() & fs::perms::others_read) != fs::perms::none, "a web server can read the output");
  require(!contains(slurp(out / ".ckdocs"), "c.html"), "the record does not disclose addresses");
  require(contains(errorOf([&] { put(out, {{"index.html", "2"}}, false); }), "use --clean"), "a site is replaced only when asked");

  put(out, {{"index.html", "2"}});
  require(listing(out) == std::vector<std::string>({".ckdocs", "index.html"}) && slurp(out / "index.html") == "2" && alone(out), "the old files are gone");

  // Everything somebody else put there stays, and is named.
  write(out / ".git/config", "[core]\n");
  write(out / ".git/objects/ab/cd", "unpushed");
  write(out / "CNAME", "docs.example.test\n");
  write(out / ".nojekyll", "");
  write(out / "a/notes.txt", "mine");
  fs::create_directories(out / "empty");
  const auto kept = put(out, {{"index.html", "3"}, {"a/b.html", "3"}, {"x/y.html", "3"}});
  require(kept == std::vector<std::string>({".git/", ".nojekyll", "CNAME", "a/notes.txt", "empty/"}), "what is kept is named: " + joined(kept));
  require(slurp(out / ".git/objects/ab/cd") == "unpushed" && slurp(out / "a/b.html") == "3" && slurp(out / "index.html") == "3" && alone(out), "beside the new site");
  put(out, {{"index.html", "4"}});
  require(slurp(out / "a/notes.txt") == "mine" && !fs::exists(out / "a/b.html") && !fs::exists(out / "x") && fs::exists(out / "empty") &&
              fs::exists(out / ".git/config") && slurp(out / "CNAME") == "docs.example.test\n",
          "the next build removes its files and the directories they leave empty");
}

void testForeignFilesInTheWay() {
  Scratch scratch;
  const auto out = scratch.root / "site";
  put(out, {{"index.html", "1"}});
  write(out / "Guide.html", "mine");
  write(out / "img", "a file");
  require(contains(errorOf([&] { put(out, {{"index.html", "2"}, {"guide.html", "2"}}); }), "holds 'Guide.html'"), "a foreign file is not overwritten, whatever its case");
  require(contains(errorOf([&] { put(out, {{"index.html", "2"}, {"img/a.png", "2"}}); }), "holds 'img'"), "nor replaced by a directory");
  fs::create_directory_symlink(scratch.root, out / "link");
  require(contains(errorOf([&] { put(out, {{"index.html", "2"}, {"link/a.png", "2"}}); }), "holds 'link'"), "nothing is written through a link");
  require(slurp(out / "index.html") == "1" && slurp(out / "Guide.html") == "mine" && alone(out), "a refused build changes nothing");
  write(out / "same.html", "2");
  put(out, {{"index.html", "2"}, {"same.html", "2"}});
  put(out, {{"index.html", "3"}});
  require(!fs::exists(out / "same.html") && fs::exists(out / "Guide.html"), "a file with the very content of the site's becomes the site's");

  // Names that change their case or turn into directories between two builds.
  put(out, {{"Page.html", "1"}, {"part", "1"}, {"dir/x.html", "1"}});
  put(out, {{"page.html", "2"}, {"part/a.html", "2"}, {"dir", "2"}});
  require(slurp(out / "page.html") == "2" && slurp(out / "part/a.html") == "2" && slurp(out / "dir") == "2", "renamed files arrive");
  require(fs::exists(out / "Guide.html"), "beside the foreign one");
}

void testWhatIsNoOutput() {
  Scratch scratch;
  const auto out = scratch.root / "work";
  write(out / "main.c", "int main;\n");
  require(contains(errorOf([&] { put(out, {{"index.html", "1"}}); }), "was not written by ckdocs (it holds 'main.c')") && listing(out).size() == 1,
          "a folder with other files is refused");
  write(scratch.root / "file", "x");
  require(contains(errorOf([&] { put(scratch.root / "file", {{"index.html", "1"}}); }), "not a directory"), "a file is refused");
  write(out / ".ckdocs", "");
  require(put(out, {{"index.html", "1"}}) == std::vector<std::string>({"main.c"}) && fs::exists(out / "index.html"), "unless an empty marker invites the site in");
  const auto parents = scratch.root / "p/q";
  require(!errorOf([&] {
             ckgit::DocsOutput output(parents / "site", false);
             throw std::runtime_error("stop");
           }).empty() && !fs::exists(scratch.root / "p"),
          "a build that fails leaves no parents behind");
}

// A gh-pages branch checked out as the output folder.
void testBranchCheckout() {
  Scratch scratch;
  const auto out = scratch.root / "pages";
  initRepository(out);
  write(out / "CNAME", "docs.example.test\n");
  write(out / ".nojekyll", "");
  commitAll(out, "first");
  put(out, {{"index.html", "1"}, {"old.html", "1"}}, false);
  commitAll(out, "site 1");
  const auto head = git(out, {"rev-parse", "HEAD"});
  put(out, {{"index.html", "2"}});
  require(git(out, {"rev-parse", "HEAD"}) == head && git(out, {"status", "--porcelain"}) == " M .ckdocs\n M index.html\n D old.html\n",
          "the checkout keeps its history and shows exactly the site's changes: " + git(out, {"status", "--porcelain"}));
}

void testKilledBuilds() {
  Scratch scratch;
  const auto out = scratch.root / "site";
  put(out, {{"index.html", "1"}});
  // A build that died while it wrote, and one in the middle of its swap.
  write(scratch.root / "site.tmp-Dead01/.ckdocs", "version=2\n");
  write(scratch.root / "site.tmp-Dead01/.ckdocs-building", "");
  write(scratch.root / "site.tmp-Dead01/site/index.html", "half");
  // One that still runs, and folders that only look alike.
  write(scratch.root / "site.tmp-Alive1/.ckdocs-building", "");
  write(scratch.root / "site.tmp-Alive1/site/index.html", "busy");
  std::optional<ckgit::SyncLock> alive = ckgit::SyncLock::tryAcquire(scratch.root / "site.tmp-Alive1/.ckdocs-building");
  require(alive.has_value(), "the fixture's lock");
  write(scratch.root / "site.tmp-backup/index.html", "backup");
  put(out, {{"index.html", "2"}});
  require(!fs::exists(scratch.root / "site.tmp-Dead01") && fs::exists(scratch.root / "site.tmp-Alive1/site/index.html") &&
              slurp(scratch.root / "site.tmp-backup/index.html") == "backup",
          "only what a dead build left is cleared up");
  alive.reset();

  fs::create_directories(scratch.root / "site.tmp-Dead02");
  fs::rename(out, scratch.root / "site.tmp-Dead02/previous");
  write(scratch.root / "site.tmp-Dead02/.ckdocs-building", "");
  ckgit::settleDocsOutput(out);
  require(slurp(out / "index.html") == "2" && !fs::exists(scratch.root / "site.tmp-Dead02"), "a site moved aside goes back");
}

// Sites and leftovers of versions that kept no record of their files.
void testOlderVersions() {
  Scratch scratch;
  const auto out = scratch.root / "site";
  const std::string head = "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"generator\" content=\"ckdocs 1.1.6\">";
  const auto older = [&](const fs::path& site) {
    write(site / "index.html", head + "<link rel=\"icon\" href=\"img/icon.png\"></head><body><a href=\"files/a%20b.pdf#p\">x</a><a href=\"../else\">y</a>"
                                     "<img src=\"_ckdocs-mermaid/" + std::string(64, 'a') + ".svg\"></body></html>");
    write(site / "index.html.md", "# x\n");
    write(site / "site-index.html", head);
    write(site / "search-index.json", "{}");
    write(site / "sitemap.xml", "<x/>");
    write(site / "img/icon.png", "i");
    write(site / "files/a b.pdf", "p");
    write(site / ("_ckdocs-mermaid/" + std::string(64, 'a') + ".svg"), "<svg/>");
    write(site / ("_ckdocs-mermaid/" + std::string(64, 'b') + ".svg"), "<svg/>");
    write(site / "old.html", "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>x</title><meta http-equiv=\"refresh\" "
                             "content=\"0; url=new.html\"><link rel=\"canonical\" href=\"new.html\"><meta name=\"robots\" content=\"noindex\">");
  };
  older(out);
  write(out / ".ckdocs", "version=1\ngenerator=ckdocs 1.1.6\npages=1\n");
  write(out / "CNAME", "docs.example.test\n");
  write(out / "mine.html", "<html>mine</html>");
  write(out / "img/mine.png", "m");
  const auto kept = put(out, {{"index.html", "2"}});
  require(listing(out) == std::vector<std::string>({".ckdocs", "CNAME", "img/", "img/mine.png", "index.html", "mine.html"}) &&
              kept == std::vector<std::string>({"CNAME", "img/", "mine.html"}),
          "its files are found by what its pages say: " + joined(listing(out)));

  // The unmarked directory of a killed build: old enough, it goes.
  const auto left = scratch.root / "site.tmp-aB3dE5";
  older(left);
  fs::permissions(left, fs::perms::owner_all);
  ckgit::settleDocsOutput(out);
  require(fs::exists(left), "a build that may still run is left alone");
  fs::last_write_time(left, fs::file_time_type::clock::now() - std::chrono::hours(2));
  ckgit::settleDocsOutput(out);
  require(!fs::exists(left), "an abandoned one is removed");
}

// No file of a site takes the place of another one, whatever the disk makes of
// their names.
void testOneFileForEachName() {
  Scratch scratch;
  const auto out = scratch.root / "site";
  require(contains(errorOf([&] { put(out, {{"a/b.html", "1"}, {"a/b.html", "2"}}); }), "two files of the site would be written to 'a/b.html'"),
          "the same name twice");
  require(contains(errorOf([&] { put(out, {{"a/b.html", "1"}, {"a", "2"}}); }), "'a/' and 'a'"), "a file where a directory is");
  for (const auto& [one, other] : std::vector<std::pair<std::string, std::string>>{{"Guide/Setup.html", "guide/setup.html"},
                                                                                   {"\xc3\x84.html", "\xc3\xa4.html"},       // Ä and ä
                                                                                   {"\xc3\xa4.html", "a\xcc\x88.html"}}) {  // ä and a with dots
    fs::create_directories(scratch.root / "disk");
    write(scratch.root / "disk" / fs::path(one), "");
    const bool one_file = fs::exists(scratch.root / "disk" / fs::path(other));
    const auto error = errorOf([&] { put(out, {{one, "1"}, {other, "2"}}); });
    if (one_file) require(contains(error, "both '" + one + "' and '" + other + "', which are one file on this disk"), "two names of one file: " + error);
    else require(error.empty() && slurp(out / one) == "1" && slurp(out / other) == "2", "two files: " + error);
    ckgit::DocsOutput output(scratch.root / "asked", true);
    require(!output.written(one), "nothing is there yet");
    output.write(one, "1");
    require(output.present(one) == one && output.present(other) == (one_file ? std::optional<std::string>(one) : std::nullopt), "what is there");
  }
}

}  // namespace

void testDocsOutput() {
  testOneFileForEachName();
  testReplacesOnlyItsFiles();
  testForeignFilesInTheWay();
  testWhatIsNoOutput();
  testBranchCheckout();
  testKilledBuilds();
  testOlderVersions();
}
