// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include "ckgit/process.hpp"
#include <vector>

#include "ckgit/ci_runner.hpp"
#include "ckgit/runner_config.hpp"
#include "ckgit/ci_runner_protocol.hpp"

namespace ckgit {

// A remote runner: a machine that runs CI jobs for a main ck-git host it
// reaches over SSH, with no repositories, state, or dashboard of its own. It
// claims jobs through the runner protocol (ci_runner_protocol.hpp), fetches
// source through the same SSH account, relays its progress live, uploads its
// outputs, and keeps nothing once a job has ended.

// Dedicated directory holding OpenSSH ControlMaster sockets for a remote runner.
// Kept separate from build_root.parent_path() so the Linux step sandbox can
// tmpfs-mask it completely without obscuring build_root.
std::filesystem::path ciRemoteSshControlDirectory(const std::filesystem::path& build_root);

// Runs runner protocol operations over SSH. Every operation is one `ssh` exec
// of the runner key's forced command; when its socket path fits, a
// ControlMaster connection in ciRemoteSshControlDirectory() avoids repeated handshakes.
class CiRemoteTransport {
 public:
  CiRemoteTransport(RunnerConfig config, std::filesystem::path config_path, unsigned protocol_version = 1);
  // Negotiate before claiming work; keep that version for the whole lease,
  // including the separate Git SSH shim process. Failed greetings never claim.
  bool negotiate(std::string_view version_hex, const std::function<bool()>& should_continue = {});
  unsigned protocolVersion() const { return protocol_version_; }
  bool supportsExecutionReport() const { return execution_report_; }
  bool supportsIsolationClaim() const { return isolation_claim_; }
  bool supportsArtifactFetch() const { return artifact_fetch_; }

  struct Result {
    int exit_code = -1;
    bool timed_out = false;
    std::string output;
    bool cancelled = false;
  };
  // Runs `command`, writing `input` to its stdin, and collects its stdout: at
  // most `output_limit` bytes of it, beyond which the operation has failed.
  Result run(const CiRunnerCommand& command, std::string_view input, std::chrono::seconds timeout,
             const std::function<bool()>& should_continue = {},
             std::size_t output_limit = kMaximumCiClaimResponseBytes + 4096) const;

  // A long-lived operation (stream) with both pipes open.
  using Session = std::unique_ptr<ProcessStream>;
  Session open(const CiRunnerCommand& command) const;
  static void close(Session& session);

  // The ssh argv up to (and including) the destination; the remote command
  // line follows as the last argument.
  std::vector<std::string> sshArguments() const;

  // GIT_SSH_COMMAND for fetching a leased job's source through the gateway.
  std::string gitSshCommand(const std::string& job_id, const std::string& token) const;
  // The URL a git fetch uses for `project` with that command.
  std::string fetchUrl(const std::string& project) const;

  const RunnerConfig& config() const { return config_; }

 private:
  RunnerConfig config_;
  std::filesystem::path config_path_;
  unsigned protocol_version_ = 1;
  bool execution_report_ = false;
  bool isolation_claim_ = false;
  bool artifact_fetch_ = false;
};

// `ck-ci-runnerd ssh-shim`: what GIT_SSH_COMMAND runs. Git calls it as
// `<shim> [ssh options] <host> "git-upload-pack '<project>.git'"`; the shim
// turns that into the gateway's lease-scoped `upload-pack` and executes ssh.
// Replaces the caller on POSIX; on Windows returns the SSH exit status.
int runCiSshShim(const std::filesystem::path& config_path, const std::string& job_id, const std::string& token,
                 const std::vector<std::string>& git_arguments, unsigned protocol_version = 1);

// Fetches source through the gateway (see gitSshCommand).
class RemoteCiSource : public CiSourceProvider {
 public:
  RemoteCiSource(const CiRemoteTransport& transport, std::string job_id, std::string token);
  void checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination) override;
  void checkout(const CiCheckoutRequest& request, const std::filesystem::path& destination,
                const std::function<bool()>& should_continue) override;
  // Downloads the bundle in parts, resuming after a lost connection.
  std::filesystem::path neededArtifact(const CiPreparedJob& prepared, const std::string& needed,
                                       const std::filesystem::path& staging,
                                       const std::function<bool()>& should_continue) override;

 private:
  const CiRemoteTransport& transport_;
  std::string job_id_;
  std::string token_;
};

// Relays a run to the main host: progress and step logs live over a `stream`
// session (each step's output also kept in a local relay file until the main
// host acknowledges it, and resent after a reconnect), outputs as resumable
// `put` uploads, and the end as `finish`. `relay_dir` holds the relay files and
// packed outputs; the caller removes it with the rest of the job's data.
class RemoteCiSink : public CiResultSink {
 public:
  RemoteCiSink(const CiRemoteTransport& transport, const CiRemoteJob& job, std::filesystem::path relay_dir,
               std::function<bool()> stop_requested, bool managed_vm_relay = false);
  ~RemoteCiSink() override;
  void runStarted(const CiRunRecord& record) override;
  void stepStarted(const CiRunRecord& record, std::size_t index) override;
  void appendLog(std::size_t index, std::string_view bytes) override;
  void stepFinished(const CiRunRecord& record, std::size_t index) override;
  void heartbeat(const CiRunRecord& record) override;
  void tick() override;
  void progress(const CiRunRecord& record) override;
  bool cancelRequested() override;
  bool leaseLost() override;
  CiArtifactRecord putArtifact(const CiArtifact& artifact, const std::filesystem::path& bundle,
                               const std::string& note, bool release) override;
  void putPagesSite(const std::filesystem::path& site) override;
  CiRunRecord finish(CiRunRecord record) override;

  // True when the job was handed back (shutdown) instead of finished.
  bool abandoned() const { return abandoned_; }

 private:
  struct StepLog {
    std::uint64_t size = 0;    // bytes in the local relay file
    std::uint64_t sent = 0;    // bytes written to the stream
    std::uint64_t acked = 0;   // bytes the main host holds
    bool ended = false;
    CiStepResult result;
  };
  bool connect();
  void disconnect();
  void send(const std::string& frame);
  void pump();
  void flushStep(std::size_t index, bool force);
  void flush(bool force);
  void readReplies();
  void handleReply(const std::string& line);
  void resend();
  void maybeHeartbeat(bool force);
  std::filesystem::path relayPath(std::size_t index) const;
  void upload(const std::string& kind, const std::string& name, const std::filesystem::path& file);
  void abandon();

  const CiRemoteTransport& transport_;
  const CiRemoteJob& job_;
  std::filesystem::path relay_dir_;
  bool relay_parent_created_ = false;
  bool managed_vm_relay_ = false;
  std::function<bool()> stop_requested_;
  bool stopping() const { return stop_requested_ && stop_requested_(); }
  CiRemoteTransport::Session session_{};
  bool connected_ = false;
  std::chrono::steady_clock::time_point last_connect_attempt_{};
  std::chrono::steady_clock::time_point greeting_deadline_{};
  std::chrono::steady_clock::time_point last_flush_{};
  std::chrono::steady_clock::time_point last_heartbeat_{};
  std::string reply_buffer_;
  std::string out_buffer_;
  std::vector<StepLog> steps_;
  std::uint64_t started_epoch_ = 0;
  std::string detail_;
  std::string execution_;
  bool cancel_ = false;
  bool lease_lost_ = false;
  bool abandoned_ = false;
  std::vector<CiDeclaredOutput> outputs_;
};

}  // namespace ckgit
