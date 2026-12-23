// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "mirror_git.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "ckgit/process.hpp"
#include "ckgit/repository_store.hpp"
#include "ckgit/temp_directory.hpp"
#include "ckgit/text.hpp"
#include "ckgit/validation.hpp"

extern char** environ;

namespace ckgit {
namespace {

namespace fs = std::filesystem;

// Reading refs and history here; a transfer has only the progress limit.
constexpr std::chrono::minutes kLocalTimeout{30};
constexpr std::chrono::hours kNoTimeout{24 * 365};
constexpr std::size_t kRefListBytes = 64 * 1024 * 1024;
constexpr std::size_t kMessageBytes = 1024 * 1024;

[[noreturn]] void failLocally(const std::string& what, const ProcessResult& result) {
  throw std::runtime_error(what + ": " +
                           (result.timed_out ? "Git took too long" : mirrorPrintable(classifyMirrorFailure(result.output).detail)));
}

// The environment of every program a mirror starts: nothing of this process
// that would select another repository, configuration, key, agent or prompt.
std::map<std::string, std::optional<std::string>> cleanEnvironment(const fs::path& home) {
  std::map<std::string, std::optional<std::string>> environment;
  for (char** item = environ; item != nullptr && *item != nullptr; ++item) {
    const std::string_view entry(*item);
    const auto name = entry.substr(0, entry.find('='));
    if (name.starts_with("GIT_") || name.starts_with("SSH_") || name.starts_with("XDG_") || name == "DISPLAY" ||
        name.starts_with("LC_") || name == "LANGUAGE") environment.emplace(name, std::nullopt);
  }
  environment["HOME"] = home.string();
  environment["LC_ALL"] = "C";
  environment["GIT_CONFIG_NOSYSTEM"] = "1";
  environment["GIT_CONFIG_GLOBAL"] = "/dev/null";
  environment["GIT_TERMINAL_PROMPT"] = "0";
  environment["GIT_OPTIONAL_LOCKS"] = "0";
  environment["GIT_NO_REPLACE_OBJECTS"] = "1";
  environment["GIT_NO_LAZY_FETCH"] = "1";
  environment["SSH_ASKPASS_REQUIRE"] = "never";
  return environment;
}

std::string shellQuote(std::string_view value) {
  std::string out = "'";
  for (const char c : value) { if (c == '\'') out += "'\\''"; else out += c; }
  return out + "'";
}

// A path inside an ssh option is split at blanks and expanded: quoted, with
// '%' doubled. A path with '$' could still name a variable, so none may.
std::string sshPath(const fs::path& path) {
  const std::string text = path.string();
  if (hasControlCharacter(text) || text.find_first_of("\"\\$") != std::string::npos || path.is_relative())
    throw std::runtime_error("the state directory has a name that ssh cannot use: " + mirrorPrintable(text));
  std::string out = "\"";
  for (const char c : text) { if (c == '%') out += '%'; out += c; }
  return out + "\"";
}

std::string sshCommand(const fs::path& key, const fs::path& known_hosts, const std::string& program) {
  std::string command = shellQuote(program) + " -F /dev/null";
  for (const std::string& option : {
           "IdentityFile=" + sshPath(key), std::string("IdentitiesOnly=yes"), std::string("IdentityAgent=none"),
           std::string("CertificateFile=none"),
           "UserKnownHostsFile=" + sshPath(known_hosts), std::string("GlobalKnownHostsFile=/dev/null"),
           std::string("StrictHostKeyChecking=yes"), std::string("UpdateHostKeys=no"),
           std::string("VerifyHostKeyDNS=no"), std::string("CheckHostIP=no"),
           std::string("BatchMode=yes"), std::string("PreferredAuthentications=publickey"),
           std::string("PasswordAuthentication=no"), std::string("KbdInteractiveAuthentication=no"),
           std::string("HostbasedAuthentication=no"), std::string("GSSAPIAuthentication=no"),
           std::string("ForwardAgent=no"), std::string("ForwardX11=no"), std::string("ClearAllForwardings=yes"),
           std::string("PermitLocalCommand=no"), std::string("ProxyCommand=none"), std::string("ProxyJump=none"),
           std::string("ControlMaster=no"), std::string("ControlPath=none"), std::string("CanonicalizeHostname=no"),
           std::string("ConnectTimeout=30"), std::string("ServerAliveInterval=15"),
           std::string("ServerAliveCountMax=8"), std::string("LogLevel=ERROR")}) {
    command += " -o " + shellQuote(option);
  }
  return command;
}

std::vector<std::string> linesOf(std::string_view text) {
  std::vector<std::string> lines;
  while (!text.empty()) {
    const auto newline = text.find('\n');
    lines.emplace_back(text.substr(0, newline));
    if (newline == std::string_view::npos) break;
    text.remove_prefix(newline + 1);
  }
  return lines;
}

std::string trimmed(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  return text;
}

std::optional<std::uint64_t> numberOf(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
  return value;
}

}  // namespace

MirrorScratch::MirrorScratch(const fs::path& root) {
  path_ = createTempDirectory(root.empty() ? fs::temp_directory_path() : root, "ckgit-mirror-");
}

MirrorScratch::~MirrorScratch() {
  std::error_code ignored;
  fs::remove_all(path_, ignored);
}

fs::path MirrorScratch::file(std::string_view name, const std::vector<std::string>& lines) const {
  const auto path = path_ / std::string(name);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  for (const auto& line : lines) out << line << '\n';
  out.close();
  if (!out) throw std::runtime_error("cannot write to the temporary directory " + path_.string());
  return path;
}

MirrorGit::MirrorGit(fs::path repository, std::function<bool()> should_continue, const fs::path& scratch_root)
    : repository_(std::move(repository)), should_continue_(std::move(should_continue)), scratch_(scratch_root),
      environment_(cleanEnvironment(scratch_.path())) {}

ProcessResult MirrorGit::local(std::vector<std::string> arguments, std::size_t limit,
                               const std::vector<std::string>* input, const std::function<void(std::string_view)>& on_output) {
  std::vector<std::string> command{"git", "--git-dir", repository_.string(), "-c", "core.hooksPath=/dev/null",
                                   "-c", "gc.auto=0", "-c", "maintenance.auto=false"};
  command.insert(command.end(), std::make_move_iterator(arguments.begin()), std::make_move_iterator(arguments.end()));
  ProcessOptions options;
  options.timeout = kLocalTimeout;
  options.output_limit = limit;
  options.environment = environment_;
  options.should_continue = should_continue_;
  options.on_output = on_output;
  if (input != nullptr) options.input_file = scratch_.file("input", *input);
  auto result = runProcess(command, options);
  if (result.cancelled) throw MirrorInterrupted();
  return result;
}

MirrorLocalRefs MirrorGit::refs() {
  const auto result = local({"for-each-ref", "--format=%(refname)%09%(objectname)%09%(objecttype)%09%(*objectname)%09%(*objecttype)",
                             "refs/heads", "refs/tags"}, kRefListBytes);
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) failLocally("cannot read the refs", result);
  MirrorLocalRefs refs;
  std::vector<std::string> nested;
  for (const auto& line : linesOf(result.output)) {
    std::array<std::string, 5> fields;
    std::istringstream in(line);
    for (auto& field : fields) std::getline(in, field, '\t');
    if (!isValidObjectId(fields[1])) throw std::runtime_error("cannot read the refs: unexpected answer of Git");
    if (fields[0].size() > kMaximumMirrorRefBytes) {
      refs.too_long.push_back(fields[0]);
      continue;
    }
    if (fields[0].starts_with("refs/heads/")) {
      if (fields[2] == "commit") refs.branches.emplace(fields[0], fields[1]);
    } else {
      MirrorTag tag{fields[1], fields[2] == "commit" ? fields[1] : fields[4] == "commit" ? fields[3] : std::string()};
      // A tag of a tag: %(*...) looks through one or all of them, depending on
      // the version of Git, so those few are resolved one by one.
      if (tag.commit.empty() && fields[4] == "tag") nested.push_back(fields[0]);
      refs.tags.emplace(fields[0], std::move(tag));
    }
  }
  for (const auto& ref : nested) {
    auto& tag = refs.tags.at(ref);
    const auto commit = local({"rev-parse", "--quiet", "--verify", "--end-of-options", tag.object + "^{commit}"}, 4096);
    if (commit.exit_code == 0 && isValidObjectId(trimmed(commit.output))) tag.commit = trimmed(commit.output);
  }
  const auto head = local({"symbolic-ref", "--quiet", "HEAD"}, 4096);
  if (const auto name = trimmed(head.output); head.exit_code == 0 && name.starts_with("refs/heads/"))
    refs.default_branch = name.substr(std::string_view("refs/heads/").size());
  return refs;
}

bool MirrorGit::hasCommit(const std::string& object) {
  return local({"cat-file", "-e", object + "^{commit}"}, 4096).exit_code == 0;
}

bool MirrorGit::contains(const std::string& newer, const std::string& older) {
  const auto result = local({"merge-base", "--is-ancestor", older, newer}, 4096);
  if (result.exit_code != 0 && result.exit_code != 1) failLocally("cannot compare two commits", result);
  return result.exit_code == 0;
}

std::map<std::string, std::string> MirrorGit::values() {
  return listRefs({"refs/heads", "refs/tags"});
}

std::map<std::string, std::string> MirrorGit::listRefs(std::vector<std::string> arguments) {
  arguments.insert(arguments.begin(), {"for-each-ref", "--format=%(refname)%09%(objectname)"});
  const auto result = local(std::move(arguments), kRefListBytes);
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) failLocally("cannot read the refs", result);
  std::map<std::string, std::string> refs;
  for (const auto& line : linesOf(result.output)) {
    const auto tab = line.find('\t');
    if (tab == std::string::npos || !isValidObjectId(std::string_view(line).substr(tab + 1)))
      throw std::runtime_error("cannot read the refs: unexpected answer of Git");
    refs.emplace(line.substr(0, tab), line.substr(tab + 1));
  }
  return refs;
}

bool MirrorGit::stillHolds(const std::vector<MirrorPlannedPush>& pushes) {
  const auto present = values();
  return std::all_of(pushes.begin(), pushes.end(), [&](const MirrorPlannedPush& push) {
    const auto found = present.find(push.ref);
    if (push.object.empty() || found == present.end()) return push.object.empty() && found == present.end();
    if (found->second == push.object) return true;
    // New commits on a branch do not take back the ones being sent.
    return push.ref.starts_with("refs/heads/") && contains(found->second, push.object);
  });
}

std::set<std::string> MirrorGit::tagsIn(const std::map<std::string, MirrorTag>& tags, const std::vector<std::string>& commits) {
  std::set<std::string> contained;
  if (tags.empty()) return contained;
  // Git answers for all tags of the repository at once, but for what they name
  // now. That counts only for a tag that names the same as in `tags`; one that
  // changed since is asked for by its commit.
  const auto present = values();
  for (const auto& commit : commits) {
    // A value mirrored long ago may be gone here after a rewrite.
    if (!hasCommit(commit)) continue;
    for (const auto& [ref, object] : listRefs({"--merged=" + commit, "refs/tags"})) {
      if (const auto tag = tags.find(ref); tag != tags.end() && tag->second.object == object) contained.insert(ref);
    }
    for (const auto& [ref, tag] : tags) {
      if (tag.commit.empty() || contained.contains(ref)) continue;
      if (const auto now = present.find(ref); now != present.end() && now->second == tag.object) continue;
      if (hasCommit(tag.commit) && contains(commit, tag.commit)) contained.insert(ref);
    }
  }
  return contained;
}

std::optional<std::uint64_t> MirrorGit::storedBytes(const std::vector<std::string>& wanted,
                                                    const std::vector<std::string>& excluded) {
  std::vector<std::string> input = wanted;
  for (const auto& object : excluded) input.push_back("^" + object);
  // --disk-usage exists since Git 2.31; an older one cannot answer.
  const auto result = local({"rev-list", "--objects", "--disk-usage", "--ignore-missing", "--stdin"}, 4096, &input);
  if (result.exit_code != 0 || result.timed_out) return std::nullopt;
  return numberOf(trimmed(result.output));
}

std::vector<std::string> MirrorGit::mainLine(const std::string& tip, const std::vector<std::string>& excluded) {
  std::vector<std::string> input{tip};
  for (const auto& object : excluded) input.push_back("^" + object);
  const auto result = local({"rev-list", "--first-parent", "--reverse", "--ignore-missing", "--stdin"},
                            256 * 1024 * 1024, &input);
  if (result.exit_code != 0 || result.timed_out || result.output_truncated) failLocally("cannot read the history", result);
  return linesOf(result.output);
}

// --- Remote

MirrorRemote::MirrorRemote(MirrorGit& git, const MirrorPaths& paths, const MirrorConfig& config, const MirrorRunOptions& options)
    : git_(git), address_(parseMirrorAddress(config.address).text()), options_(options), environment_(git.environment()) {
  const auto directory = mirrorDirectory(paths.state_root, config.project);
  environment_["GIT_SSH_COMMAND"] = sshCommand(fs::absolute(mirrorKeyPath(paths.state_root, config.project)),
                                               fs::absolute(directory / "known_hosts"), options.ssh_program);
  // Otherwise Git runs the program once more to find out what it is.
  environment_["GIT_SSH_VARIANT"] = "ssh";
  environment_["GIT_ALLOW_PROTOCOL"] = "ssh";
  environment_["GIT_PROTOCOL_FROM_USER"] = "0";
}

// Work happens in an empty repository of its own that borrows the hosted
// repository's objects. The configuration of the hosted repository (which
// could rewrite addresses or name another program), its hooks, locks and refs
// play no part in a transfer, and nothing that is received reaches it.
fs::path MirrorRemote::workspace(std::string_view name) {
  const auto path = git_.scratch().path() / std::string(name);
  std::error_code ignored;
  if (fs::exists(path, ignored)) return path;
  const auto format = git_.local({"rev-parse", "--show-object-format"}, 4096);
  std::vector<std::string> command{"git", "init", "--quiet", "--bare", "--template="};
  if (const auto value = trimmed(format.output); format.exit_code == 0 && !value.empty() && value != "sha1")
    command.push_back("--object-format=" + value);
  command.push_back(path.string());
  ProcessOptions options;
  options.timeout = std::chrono::minutes(5);
  options.environment = environment_;
  const auto result = runProcess(command, options);
  if (result.exit_code != 0 || result.timed_out) failLocally("cannot create a working repository", result);
  fs::create_directories(path / "objects" / "info");
  std::ofstream alternates(path / "objects" / "info" / "alternates", std::ios::binary);
  alternates << fs::absolute(git_.repository() / "objects").string() << '\n';
  alternates.close();
  if (!alternates) throw std::runtime_error("cannot create a working repository in the temporary directory");
  return path;
}

ProcessResult MirrorRemote::run(const fs::path& workspace, std::vector<std::string> arguments, std::size_t limit,
                                const std::function<void(std::string_view)>& on_output) {
  // Low priority and little memory: this may run for hours beside the pushes
  // of the people who use the server.
  std::vector<std::string> command{"nice", "-n", "10", "git", "--git-dir", workspace.string(),
                                   "-c", "core.hooksPath=/dev/null", "-c", "gc.auto=0", "-c", "maintenance.auto=false",
                                   "-c", "pack.threads=1", "-c", "pack.windowMemory=64m", "-c", "pack.deltaCacheSize=32m",
                                   "-c", "credential.helper=", "-c", "push.gpgSign=false", "-c", "push.negotiate=false",
                                   "-c", "transfer.credentialsInUrl=die"};
  command.insert(command.end(), std::make_move_iterator(arguments.begin()), std::make_move_iterator(arguments.end()));
  auto last_sign = std::chrono::steady_clock::now();
  bool stalled = false;
  ProcessOptions options;
  options.timeout = kNoTimeout;
  options.output_limit = limit;
  options.environment = environment_;
  options.on_output = [&](std::string_view bytes) {
    last_sign = std::chrono::steady_clock::now();
    if (on_output) on_output(bytes);
  };
  options.should_continue = [&] {
    if (std::chrono::steady_clock::now() - last_sign > options_.progress_limit) {
      stalled = true;
      return false;
    }
    return !options_.should_continue || options_.should_continue();
  };
  auto result = runProcess(command, options);
  if (stalled) throw MirrorTransportError({MirrorProblem::kNetwork, "the transfer stood still for " +
      std::to_string(std::chrono::duration_cast<std::chrono::seconds>(options_.progress_limit).count()) + " seconds"});
  if (result.cancelled) throw MirrorInterrupted();
  return result;
}

std::map<std::string, std::string> MirrorRemote::refs() {
  const auto result = run(workspace("push.git"), {"ls-remote", "--quiet", "--heads", "--tags", "--", address_}, kRefListBytes, {});
  if (result.exit_code != 0) throw MirrorTransportError(classifyMirrorFailure(result.output));
  if (result.output_truncated) throw std::runtime_error("the destination has too many refs");
  std::map<std::string, std::string> refs;
  for (const auto& line : linesOf(result.output)) {
    // Banners and warnings of ssh share the output; a ref line is exact.
    const auto tab = line.find('\t');
    if (tab == std::string::npos || !isValidObjectId(std::string_view(line).substr(0, tab))) continue;
    const auto ref = line.substr(tab + 1);
    if ((ref.starts_with("refs/heads/") || ref.starts_with("refs/tags/")) && !ref.ends_with("^{}") &&
        ref.size() <= kMaximumMirrorRefBytes)
      refs.insert_or_assign(ref, line.substr(0, tab));
  }
  return refs;
}

MirrorRelation MirrorRemote::relation(const std::string& ref, const std::string& here, const std::string& there) {
  if (here == there) return MirrorRelation::kSame;
  if (git_.hasCommit(there)) {
    if (git_.contains(here, there)) return MirrorRelation::kHereNewer;
    return git_.contains(there, here) ? MirrorRelation::kThereNewer : MirrorRelation::kDiverged;
  }
  // The destination has a commit this server has never seen. Only its history
  // tells whether ours is part of it: fetched into a repository that is
  // thrown away, without file contents where the destination can leave them out.
  const auto compare = workspace("compare.git");
  const auto fetched = run(compare, {"fetch", "--quiet", "--progress", "--no-tags", "--no-write-fetch-head",
                                     "--no-auto-maintenance", "--no-recurse-submodules", "--filter=tree:0", "--",
                                     address_, "+" + ref + ":refs/compare/" + there}, kMessageBytes, {});
  if (fetched.exit_code != 0) throw MirrorTransportError(classifyMirrorFailure(fetched.output));
  ProcessOptions options;
  options.timeout = kLocalTimeout;
  options.environment = environment_;
  options.should_continue = options_.should_continue;
  const auto result = runProcess({"git", "--git-dir", compare.string(), "merge-base", "--is-ancestor", here, there}, options);
  if (result.cancelled) throw MirrorInterrupted();
  if (result.exit_code == 0) return MirrorRelation::kThereNewer;
  // The ref may have moved between the listing and the fetch; then `there` is
  // not among the commits received, and the next run compares again.
  if (result.exit_code != 1) throw MirrorTransportError({MirrorProblem::kNetwork, "the destination changed during the comparison"});
  return MirrorRelation::kDiverged;
}

MirrorPushReport MirrorRemote::push(const std::vector<MirrorPlannedPush>& pushes,
                                    const std::function<void(std::string_view)>& on_progress) {
  std::vector<std::string> arguments{"push", "--porcelain", "--progress", "--no-verify", "--no-follow-tags",
                                     "--recurse-submodules=no", "--no-signed", "--thin"};
  for (const auto& push : pushes) {
    if (push.expected) arguments.push_back("--force-with-lease=" + push.ref + ":" + *push.expected);
  }
  arguments.insert(arguments.end(), {"--", address_});
  for (const auto& push : pushes) arguments.push_back(push.object + ":" + push.ref);
  const auto result = run(workspace("push.git"), std::move(arguments), kRefListBytes, on_progress);
  auto report = parseMirrorPushReport(result.output);
  if (report.refs.empty()) {
    throw MirrorTransportError(result.exit_code == 0 ? MirrorFailure{MirrorProblem::kUnknown, "Git did not report what it pushed"}
                                                     : classifyMirrorFailure(result.output));
  }
  return report;
}

}  // namespace ckgit
