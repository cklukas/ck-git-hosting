// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// `needs_artifacts:` on a remote runner: what a runner may ask for, what the
// server hands out, and what the runner accepts.

#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "ci_lab.hpp"
#include "ckgit/ci_gateway.hpp"
#include "ckgit/ci_remote.hpp"
#include "ckgit/ci_runner_protocol.hpp"
#include "ckgit/server_config.hpp"

namespace {

using cilab::check;
using cilab::failureOf;
using cilab::Lab;

constexpr char kPipeline[] =
    "version: 2\non: { branches: [main] }\njobs:\n"
    "  - name: build\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: bits, paths: [out] }\n"
    "  - name: other\n    runs_on: [primary]\n    steps:\n      - run: [make]\n    artifacts: { name: private-bits, paths: [out] }\n"
    "  - name: pack\n    needs: [build]\n    needs_artifacts: [build]\n    runs_on: [windows]\n"
    "    steps:\n      - run: [make]\n";

ckgit::ServerConfig configOf(const Lab& lab) {
  ckgit::ServerConfig config;
  config.repo_root = lab.repositories;
  config.state_root = lab.state;
  return config;
}

struct Reply {
  int code = 0;
  std::string text;
};
Reply ask(const Lab& lab, const std::string& runner, const std::string& line) {
  const auto command = ckgit::parseCiRunnerCommand(line);
  check(command.has_value(), "the command parses: " + line);
  const auto in_path = lab.root / "gateway.in";
  const auto out_path = lab.root / "gateway.out";
  std::ofstream(in_path, std::ios::trunc).flush();
  const int in = ::open(in_path.c_str(), O_RDONLY);
  const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  Reply reply;
  reply.code = ckgit::runCiGateway(configOf(lab), runner, *command, in, out);
  ::close(in);
  ::close(out);
  reply.text = cilab::readAll(out_path);
  return reply;
}

void testGrammar() {
  const std::string id = "00000000000000000001-aaaaaaaa";
  const std::string other = "00000000000000000002-aaaaaaaa";
  const std::string head = "ckgit-runner 2 ";
  const std::string tail = id + " " + std::string(32, 'a');
  const auto parses = [](const std::string& line) {
    const auto command = ckgit::parseCiRunnerCommand(line);
    if (command) check(ckgit::formatCiRunnerCommand(*command) == line, "it formats back to its line: " + line);
    return command.has_value();
  };
  check(parses(head + "claim 0 artifacts") && ckgit::parseCiRunnerCommand(head + "claim 0 artifacts")->artifacts,
        "a claim says that the runner fetches artifacts");
  check(parses(head + "claim 0 lpac artifacts"), "also beside its isolation");
  check(!parses("ckgit-runner 1 claim 0 artifacts"), "protocol 1 has no such claim");
  check(!parses(head + "claim 0 artifacts lpac") && !parses(head + "claim 0 artifacts artifacts"),
        "in this order and once");
  check(parses(head + "artifacts " + tail) && !parses(head + "artifacts " + tail + " more"), "the list");
  const std::string fetch = head + "fetch " + tail + " " + other + " bits ";
  check(parses(fetch + "0 1") && parses(fetch + "4194304 4194304"), "a part");
  check(!parses(fetch + "0 0") && !parses(fetch + "0 4194305") && !parses(fetch + "-1 5") && !parses(fetch + "0"),
        "never nothing, and never more than one part");
  check(!parses(head + "fetch " + tail + " " + other + " ../bits 0 1") &&
            !parses(head + "fetch " + tail + " ../x bits 0 1"),
        "neither name can leave its folder");

  const std::vector<ckgit::CiNeededArtifact> list{{"build it", other, "bits", 7, std::string(64, 'c')}};
  const auto text = ckgit::formatCiNeededArtifacts(list);
  const auto parsed = ckgit::parseCiNeededArtifacts(text);
  check(parsed.size() == 1 && parsed[0].job == "build it" && parsed[0].run_id == other && parsed[0].name == "bits" &&
            parsed[0].bytes == 7 && parsed[0].sha256 == list[0].sha256,
        "the list arrives as it was sent");
  for (const auto& broken : {std::string(), std::string("artifacts=2\n") + text.substr(text.find('\n') + 1),
                             std::string("artifacts=1\n"), std::string("artifacts=1\nx bits 7 y z\n")})
    check(!failureOf([&] { ckgit::parseCiNeededArtifacts(broken); }).empty(), "a broken list is refused");
}

// The state in which `pack` is claimed by a remote runner: its artifact built.
struct Claimed {
  explicit Claimed(Lab& lab, const std::string& bytes) {
    run = lab.push(lab.commit(kPipeline));
    while (const auto claim = lab.claim()) lab.finish(*claim, ckgit::CiRunStatus::Success, bytes);
    ckgit::CiRunnerRecord runner;
    runner.name = "winbox";
    runner.labels = {"windows"};
    ckgit::writeCiRunnerRecord(lab.state, runner);
    check(ask(lab, "winbox", "ckgit-runner 2 hello 31").text.find("\nartifact_fetch=1\n") != std::string::npos,
          "the server says that it hands out artifacts");
    check(ask(lab, "winbox", "ckgit-runner 2 claim 0").text == "none\n",
          "an older runner is not given the job");
    const auto remote = ckgit::parseCiClaimResponse(ask(lab, "winbox", "ckgit-runner 2 claim 0 artifacts").text);
    check(remote && remote->prepared.job.workflow_job == "pack", "a runner that can fetch is");
    job = *remote;
    tail = job.prepared.job.job_id + " " + job.token;
  }
  std::string run, tail;
  ckgit::CiRemoteJob job;
};

void testServerHandsOutOnlyWhatIsDeclared() {
  Lab lab;
  const std::string bytes = "the bundle";
  const Claimed claimed(lab, bytes);
  const auto build = lab.child(claimed.run, "build");
  const auto other = lab.child(claimed.run, "other");
  const std::string fetch = "ckgit-runner 2 fetch " + claimed.tail + " ";

  const auto list = ckgit::parseCiNeededArtifacts(ask(lab, "winbox", "ckgit-runner 2 artifacts " + claimed.tail).text);
  check(list.size() == 1 && list[0].job == "build" && list[0].run_id == build && list[0].name == "bits" &&
            list[0].bytes == bytes.size() && list[0].sha256 == ckgit::sha256Hex(bytes),
        "the one declared artifact is offered");
  check(ask(lab, "winbox", fetch + build + " bits 0 10").text == bytes, "it can be fetched whole");
  check(ask(lab, "winbox", fetch + build + " bits 4 3").text == bytes.substr(4, 3), "and in parts");

  const auto refused = [&](const Reply& reply, const std::string& what) {
    check(reply.code != 0 && reply.text.rfind("error ", 0) == 0, what + " is refused, not " + reply.text);
  };
  refused(ask(lab, "winbox", fetch + build + " bits 4 7"), "a part beyond the end");
  refused(ask(lab, "winbox", fetch + build + " bits 18446744073709551615 1"), "a part far beyond the end");
  refused(ask(lab, "winbox", fetch + other + " private-bits 0 1"), "an artifact the job does not name");
  refused(ask(lab, "winbox", fetch + build + " private-bits 0 1"), "a name of another job");
  refused(ask(lab, "another", fetch + build + " bits 0 1"), "another runner");
  const std::string wrong = claimed.job.prepared.job.job_id + " " + std::string(claimed.job.token.size(), 'a');
  refused(ask(lab, "winbox", "ckgit-runner 2 artifacts " + wrong), "a wrong token");

  lab.finish(*ckgit::loadCiClaim(lab.state, claimed.job.prepared.job.job_id));
  refused(ask(lab, "winbox", fetch + build + " bits 0 1"), "a job that is over");
}

// Stands in for ssh: answers the two operations from files.
void fakeServer(const std::filesystem::path& program, const std::filesystem::path& data) {
  std::ofstream out(program, std::ios::trunc);
  out << "#!/bin/sh\nfor arg do command=$arg; done\nset -- $command\ncd '" << data.string() << "' || exit 9\n"
      << "case $3 in\n"
      << "hello) printf 'ok\\nprotocol=2\\nartifact_fetch=1\\n';;\n"
      << "artifacts) cat list;;\n"
      << "fetch) echo \"$8 $9\" >> asked\n"
      << "  if [ -f drop ]; then rm drop; exit 255; fi\n"
      << "  dd if=bundle bs=1048576 skip=$(($8 / 1048576)) count=$((($9 + 1048575) / 1048576)) 2>/dev/null;;\n"
      << "esac\n";
  out.close();
  check(::chmod(program.c_str(), 0700) == 0, "the stand-in for ssh is executable");
}

void testRunnerFetchesInPartsAndVerifies() {
  Lab lab;
  const auto data = lab.root / "server";
  std::filesystem::create_directory(data);
  std::string bundle(5u << 20, 'x');
  for (std::size_t i = 0; i < bundle.size(); i += 4093) bundle[i] = static_cast<char>('a' + i % 23);
  std::ofstream(data / "bundle", std::ios::binary) << bundle;
  const std::string source = "00000000000000000002-aaaaaaaa";
  const auto offer = [&](const std::string& sha) {
    std::ofstream(data / "list", std::ios::trunc)
        << ckgit::formatCiNeededArtifacts({{"build", source, "bits", bundle.size(), sha}});
  };
  offer(ckgit::sha256Hex(bundle));
  ckgit::RunnerConfig config;
  config.server = "runner@example.invalid";
  config.build_root = lab.root / "build";
  config.ssh_program = lab.root / "ssh";
  std::filesystem::create_directory(config.build_root);
  fakeServer(config.ssh_program, data);
  ckgit::CiRemoteTransport transport(config, lab.root / "runner.ini");
  check(transport.negotiate("31") && transport.supportsArtifactFetch(), "the runner knows that it can fetch");
  ckgit::RemoteCiSource remote(transport, "00000000000000000001-aaaaaaaa", std::string(32, 'a'));
  std::ofstream(data / "drop").flush();
  const auto staging = lab.root / "bits.tar";
  const auto file = remote.neededArtifact({}, "build", staging, [] { return true; });
  check(cilab::readAll(file) == bundle, "the bundle arrives whole");
  check(cilab::readAll(data / "asked") == "0 4194304\n0 4194304\n4194304 1048576\n",
        "in parts, and a lost connection repeats only its part: " + cilab::readAll(data / "asked"));

  check(failureOf([&] { remote.neededArtifact({}, "docs", staging, [] { return true; }); }).find("'docs'") !=
            std::string::npos,
        "a job the server does not offer is named");
  offer(std::string(64, 'e'));
  check(failureOf([&] { remote.neededArtifact({}, "build", staging, [] { return true; }); }).find("damaged") !=
            std::string::npos,
        "a bundle with another checksum is refused");
  check(failureOf([&] { remote.neededArtifact({}, "build", staging, [] { return false; }); }).find("interrupted") !=
            std::string::npos,
        "a cancelled job stops fetching");
}

}  // namespace

void testCiArtifactFetch() {
  cilab::runTest("testGrammar", testGrammar);
  cilab::runTest("testServerHandsOutOnlyWhatIsDeclared", testServerHandsOutOnlyWhatIsDeclared);
  cilab::runTest("testRunnerFetchesInPartsAndVerifies", testRunnerFetchesInPartsAndVerifies);
}
