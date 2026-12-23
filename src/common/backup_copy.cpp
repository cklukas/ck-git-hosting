// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/backup_copy.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "ckgit/backup_schedule.hpp"
#include "ckgit/durable_file.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/process.hpp"
#include "ckgit/recovery.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/validation.hpp"

namespace ckgit {
namespace {
namespace fs = std::filesystem;

constexpr std::string_view kMarker = ".ckgit-backup-root";
constexpr std::string_view kManifest = "manifest.sha256";
// The first copy may cross a slow line; after that only changes do.
constexpr std::chrono::hours kTimeout{48};
constexpr std::size_t kNamesPerCommand = 100;

std::string shellQuoted(std::string_view value) {
  std::string result = "'";
  for (const char character : value) {
    if (character == '\'') result += "'\\''";
    else result += character;
  }
  return result + "'";
}

// Runs the same shell commands here or on the other machine. Both see names
// only inside single quotes, which nothing in a name can end.
class Destination {
 public:
  explicit Destination(const BackupCopy& copy) : copy_(copy) {
    const auto parsed = parseBackupCopyDestination(copy.destination);
    if (!parsed.has_value()) throw std::runtime_error("the destination is neither a directory nor USER@HOST:/DIRECTORY");
    directory_ = parsed->directory.string();
    if (parsed->target.empty()) return;
    // Everything the connection depends on is in server.ini. A configuration
    // file of the account could name programs to run, and an unknown host key
    // is refused, never asked about.
    shell_ = {"ssh", "-F", "/dev/null", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes", "-o", "UpdateHostKeys=no",
              "-o", "ClearAllForwardings=yes", "-o", "ConnectTimeout=30", "-o", "ServerAliveInterval=30",
              "-o", "ServerAliveCountMax=10"};
    if (copy.key.has_value()) {
      shell_.insert(shell_.end(), {"-o", "IdentitiesOnly=yes", "-i", copy.key->string()});
    }
    if (copy.port.has_value()) shell_.insert(shell_.end(), {"-p", std::to_string(*copy.port)});
    shell_.insert(shell_.end(), {"--", parsed->target});
  }

  const std::string& directory() const { return directory_; }

  // `commands` run in the destination directory and end at the first failure.
  std::string run(const std::string& commands, const std::string& what) {
    const auto script = copy_.scratch / "commands";
    std::error_code ignored;
    fs::remove(script, ignored);
    replaceFileDurably(copy_.scratch, "commands", "set -eu\nLC_ALL=C\nexport LC_ALL\numask 077\ncd " + shellQuoted(directory_) + "\n" + commands);
    auto arguments = shell_;
    if (arguments.empty()) arguments = {"sh", "-s"};
    else arguments.push_back("sh -s");
    ProcessOptions options;
    options.input_file = script;
    return finish(arguments, options, what);
  }

  // Puts one file there.
  void send(const std::string& content, const std::string& name) {
    replaceFileDurably(copy_.scratch, "content", content);
    const std::string command = "umask 077; cat > " + shellQuoted(directory_ + "/" + name);
    auto arguments = shell_;
    if (arguments.empty()) arguments = {"sh", "-c", command};
    else arguments.push_back("sh -c " + shellQuoted(command));
    ProcessOptions options;
    options.input_file = copy_.scratch / "content";
    finish(arguments, options, "a list could not be sent");
  }

  // Streams the files named in `names` (each ended by a zero byte) from
  // `source` into the directory `name` there.
  void sendFiles(const fs::path& source, const std::string& names, const std::string& name) {
    replaceFileDurably(copy_.scratch, "names", names);
    const std::string unpack = "umask 077; cd " + shellQuoted(directory_ + "/" + name) + " && tar -xpf -";
    std::vector<std::string> arguments{"sh", "-c",
                                       "COPYFILE_DISABLE=1; export COPYFILE_DISABLE; source=$1; names=$2; shift 2; "
                                       "tar -cf - -C \"$source\" --null -T \"$names\" | \"$@\"",
                                       "ckgit-copy", source.string(), (copy_.scratch / "names").string()};
    if (shell_.empty()) {
      arguments.insert(arguments.end(), {"sh", "-c", unpack});
    } else {
      arguments.insert(arguments.end(), shell_.begin(), shell_.end());
      arguments.push_back("sh -c " + shellQuoted(unpack));
    }
    finish(arguments, {}, "the files could not be sent");
  }

 private:
  static std::string finish(const std::vector<std::string>& arguments, ProcessOptions options, const std::string& what) {
    options.timeout = kTimeout;
    options.output_limit = 80 * 1024 * 1024;
    const auto result = runProcess(arguments, options);
    if (result.exit_code != 0 || result.timed_out || result.output_truncated) {
      throw std::runtime_error(what + (result.timed_out ? " in time" : "") + ": " + result.output.substr(0, 2000));
    }
    return result.output;
  }

  const BackupCopy& copy_;
  std::string directory_;
  std::vector<std::string> shell_;
};

constexpr std::string_view kHashTool =
    "if command -v sha256sum >/dev/null 2>&1; then hash() { sha256sum \"$@\"; }\n"
    "elif command -v shasum >/dev/null 2>&1; then hash() { shasum -a 256 \"$@\"; }\n"
    "else echo 'sha256sum or shasum is needed there' >&2; exit 1; fi\n";

// What is there: the identity, whether hard links work, and every backup with
// the digest of its manifest.
struct Remote {
  std::string id;
  bool links{false};
  std::map<std::string, std::string> sets;
};

Remote look(Destination& destination) {
  const auto output = destination.run(
      std::string(kHashTool) +
          "if [ -f .ckgit-backup-root ]; then echo \"id $(cat .ckgit-backup-root)\"; fi\n"
          "rm -rf .ckgit-copy-*\n"
          "mkdir .ckgit-copy-probe\n"
          ": > .ckgit-copy-probe/a\n"
          "if ln .ckgit-copy-probe/a .ckgit-copy-probe/b 2>/dev/null; then echo links; fi\n"
          "rm -rf .ckgit-copy-probe\n"
          "for set in [0-9]*Z; do\n"
          "  if [ -f \"$set/manifest.sha256\" ]; then echo \"set $set $(hash < \"$set/manifest.sha256\")\"; fi\n"
          "done\n",
      "the destination cannot be used");
  Remote remote;
  std::istringstream lines(output);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream fields(line);
    std::string kind, first, second;
    fields >> kind >> first >> second;
    if (kind == "id") remote.id = first;
    if (kind == "links") remote.links = true;
    if (kind == "set" && parseBackupSetName(first).has_value() && isValidSha256Hex(second)) remote.sets[first] = second;
  }
  return remote;
}

std::vector<BackupSet> setsOf(const Remote& remote) {
  std::vector<BackupSet> sets;
  for (const auto& [name, digest] : remote.sets) sets.push_back({name, *parseBackupSetName(name)});
  return sets;
}

// Runs `command` for many names at a time: one process for each file would
// take minutes for a few ten thousand of them.
void forNames(std::string& script, const std::string& before, const std::vector<std::string>& names, const std::string& after) {
  for (std::size_t start = 0; start < names.size(); start += kNamesPerCommand) {
    script += before;
    for (std::size_t index = start; index < std::min(start + kNamesPerCommand, names.size()); ++index) script += " " + names[index];
    script += after + "\n";
  }
}

// Compares files below `directory` there with their digests and returns the
// names of those that are damaged or missing.
std::vector<std::string> findDamage(Destination& destination, const std::string& directory,
                                    const std::map<std::string, BackupFile>& files) {
  std::string list, script = "cd " + shellQuoted(directory) + "\n" + std::string(kHashTool);
  std::size_t listed = 0;
  std::vector<std::string> odd;
  for (const auto& [name, file] : files) {
    // The usual list format has to escape these, which not every tool reads.
    if (name.find_first_of("\n\\\r") == std::string::npos) {
      list += file.sha256 + "  " + name + "\n";
      ++listed;
      continue;
    }
    script += "case \"$(hash < " + shellQuoted(name) + ")\" in " + file.sha256 + "*) ;; *) echo 'ODD " + std::to_string(odd.size()) + "' ;; esac\n";
    odd.push_back(name);
  }
  if (!list.empty()) {
    destination.send(list, ".ckgit-copy-list");
    const auto result = shellQuoted(destination.directory() + "/.ckgit-copy-result");
    script += "hash -c " + shellQuoted(destination.directory() + "/.ckgit-copy-list") + " > " + result + " 2>/dev/null || true\n" +
              "grep -v ': OK$' " + result + " || true\necho \"READ $(grep -c '' " + result + ")\"\n";
  }
  std::vector<std::string> damaged;
  std::size_t read = 0;
  std::istringstream output(destination.run(script, "the copy cannot be read back"));
  for (std::string line; std::getline(output, line);) {
    if (line.starts_with("ODD ")) {
      const auto index = std::stoul(line.substr(4));
      if (index < odd.size()) damaged.push_back(odd[index]);
    } else if (line.starts_with("READ ")) {
      read = std::stoul(line.substr(5));
    } else if (const auto end = line.rfind(": FAILED"); end != std::string::npos) {
      damaged.push_back(line.substr(0, end));
    }
  }
  // A tool that gave up in the middle has not found the rest to be good.
  if (read != listed) {
    throw std::runtime_error("the copy cannot be read back: " + std::to_string(read) + " of " + std::to_string(listed) + " files were looked at");
  }
  return damaged;
}

class Transfer {
 public:
  Transfer(const BackupCopy& copy, Destination& destination, Remote& remote)
      : copy_(copy), destination_(destination), remote_(remote) {
    const auto text = readBoundedFile(copy.root / copy.set / kManifest, kMaximumBackupManifestBytes);
    manifest_ = readBackupManifest(text);
    digest_ = sha256Hex(text);
    manifest_.files[std::string(kManifest)] = {text.size(), digest_};
    for (const auto& [name, file] : manifest_.files) bytes_ += file.bytes;
  }

  std::uint64_t bytes() const { return bytes_; }
  bool present() const {
    const auto found = remote_.sets.find(copy_.set);
    return found != remote_.sets.end() && found->second == digest_;
  }

  std::vector<std::string> damage() const { return findDamage(destination_, copy_.set, manifest_.files); }

  // Builds the backup there beside the others and returns the bytes sent.
  // `distrusted` files are sent even when the base seems to have them.
  std::uint64_t place(const std::set<std::string>& distrusted) {
    BackupManifest base;
    std::string base_name;
    if (remote_.links && !remote_.sets.empty()) {
      // The newest backup there, whether or not it still exists here.
      base_name = remote_.sets.rbegin()->first;
      base = manifestThere(base_name);
    }
    std::uint64_t sent_bytes = 0;
    std::map<std::string, BackupFile> sent;
    std::map<std::string, std::vector<std::string>> linked;  // by directory
    std::string names;
    for (const auto& [name, file] : manifest_.files) {
      const auto earlier = base.files.find(name);
      if (earlier != base.files.end() && earlier->second == file && !distrusted.contains(name)) {
        linked[fs::path(name).parent_path().generic_string()].push_back(shellQuoted("../" + base_name + "/" + name));
      } else {
        sent.emplace(name, file);
        names += name;
        names += '\0';
        sent_bytes += file.bytes;
      }
    }
    const std::string stage = ".ckgit-copy-" + copy_.set;
    std::string script = "mkdir " + shellQuoted(stage) + "\ncd " + shellQuoted(stage) + "\n";
    std::vector<std::string> directories;
    for (const auto& name : manifest_.directories) directories.push_back(shellQuoted(name));
    forNames(script, "mkdir", directories, "");
    for (const auto& [directory, sources] : linked) {
      forNames(script, "ln", sources, " " + shellQuoted((directory.empty() ? std::string(".") : directory) + "/"));
    }
    if (copy_.log) copy_.log("sending " + std::to_string(sent.size()) + " file(s) to " + copy_.destination);
    destination_.run(script, "the copy could not be prepared");
    destination_.sendFiles(copy_.root / copy_.set, names, stage);
    if (const auto damaged = findDamage(destination_, stage, sent); !damaged.empty()) {
      throw std::runtime_error("what arrived is not what was sent: " + damaged.front());
    }
    // On the disk before it gets the name under which it counts.
    const auto set = shellQuoted(copy_.set);
    destination_.run("sync\nif [ -e " + set + " ]; then mv " + set + " .ckgit-copy-replaced; fi\nmv " + shellQuoted(stage) + " " + set +
                         "\nsync\nrm -rf .ckgit-copy-*\n",
                     "the copy could not be finished");
    remote_.sets[copy_.set] = digest_;
    return sent_bytes;
  }

 private:
  BackupManifest manifestThere(const std::string& name) {
    std::string text;
    const auto here = copy_.root / name / kManifest;
    if (fs::exists(here)) text = readBoundedFile(here, kMaximumBackupManifestBytes);
    if (sha256Hex(text) != remote_.sets.at(name)) {
      text = destination_.run("cat " + shellQuoted(name + "/" + std::string(kManifest)) + "\n", "the newest copy cannot be read");
    }
    return readBackupManifest(text);
  }

  const BackupCopy& copy_;
  Destination& destination_;
  Remote& remote_;
  BackupManifest manifest_;
  std::string digest_;
  std::uint64_t bytes_{};
};

}  // namespace

BackupCopyResult copyBackup(const BackupCopy& copy) {
  Destination destination(copy);
  auto remote = look(destination);
  BackupCopyResult result;
  if (!remote.id.empty()) {
    result.root_id = remote.id;
  } else {
    if (!copy.root_id.empty() && !copy.new_directory) {
      throw std::runtime_error("the destination is not the directory of the earlier copies; if its disk is not connected, connect it; "
                               "if this is a new one, run the backup once with --new-directory");
    }
    result.root_id = newIdentity();
    destination.run("echo " + result.root_id + " > .ckgit-copy-id\nmv .ckgit-copy-id " + std::string(kMarker) + "\n",
                    "the destination cannot be written");
  }
  // The same dates that are settled here can be on the backups there.
  const auto dates = settleBackupDates(setsOf(remote), copy.now, copy.clock_is_right);
  result.clock_doubt = dates.doubt;
  std::string renames;
  for (const auto& [from, to] : dates.renames) {
    renames += "mv " + shellQuoted(from) + " " + shellQuoted(to) + "\n";
    auto entry = remote.sets.extract(from);
    entry.key() = to;
    remote.sets.insert(std::move(entry));
    if (copy.log) copy.log("the clock was wrong when the copy " + from + " was made; it is now " + to);
  }
  if (!renames.empty()) destination.run(renames, "copies with wrong dates could not be renamed");
  Transfer transfer(copy, destination, remote);
  result.bytes = transfer.bytes();
  if (!transfer.present()) result.new_bytes = transfer.place({});
  if (copy.verify) {
    if (copy.log) copy.log("reading back the copy of " + copy.set);
    if (const auto damaged = transfer.damage(); !damaged.empty()) {
      result.repaired = damaged.size();
      result.new_bytes += transfer.place({damaged.begin(), damaged.end()});
      if (const auto still = transfer.damage(); !still.empty()) {
        throw std::runtime_error("files of the copy go bad there, such as " + still.front() + "; check the disk of the destination");
      }
    }
  }

  std::string cleanup = "rm -rf .ckgit-copy-*\n";
  std::vector<std::string> expired;
  if (!copy.keep_all && result.clock_doubt.empty()) expired = expiredBackupSets(setsOf(remote), copy.keep_daily, copy.keep_weekly);
  // Whatever its date: the backup that was just brought there stays.
  std::erase(expired, copy.set);
  for (const auto& name : expired) {
    // First out of the way, so that half a backup never carries its name.
    cleanup += "mv " + shellQuoted(name) + " .ckgit-copy-old\nrm -rf .ckgit-copy-old\n";
  }
  destination.run(cleanup, "expired copies could not be removed");
  return result;
}

}  // namespace ckgit
