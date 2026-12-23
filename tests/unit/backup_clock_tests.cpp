// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Backups are named after the time and removed for their age. A small computer
// without a battery starts with an old time, and somebody can set a clock to
// the wrong year; neither may cost a backup.

#include "ckgit/backup_schedule.hpp"
#include "ckgit/backup_status.hpp"
#include "ckgit/server_doctor.hpp"

#include <set>

#include "backup_fixture.hpp"

namespace {

using namespace ckgit_test;

std::vector<ckgit::BackupSet> setsAt(const std::vector<std::uint64_t>& times) {
  std::vector<ckgit::BackupSet> sets;
  for (const auto time : times) sets.push_back({ckgit::backupSetName(time), time});
  return sets;
}

std::vector<std::uint64_t> targets(const ckgit::BackupDates& dates) {
  std::vector<std::uint64_t> result;
  for (const auto& [from, to] : dates.renames) result.push_back(*ckgit::parseBackupSetName(to));
  return result;
}

void testDates() {
  constexpr std::uint64_t kNight = 3 * 3600, kNow = kStart + 20 * kDay + 12 * 3600;
  const auto sound = setsAt({kStart + kNight, kStart + 20 * kDay + kNight});
  for (const bool right : {false, true}) {
    const auto dates = ckgit::settleBackupDates(sound, kNow, right);
    require(dates.renames.empty() && dates.doubt.empty(), "backups of the past are in order");
    const auto moment = ckgit::settleBackupDates(setsAt({kNow + 60}), kNow, right);
    require(moment.renames.empty() && moment.doubt.empty(), "a minute is not a contradiction");
  }

  // Ten daily backups, and a clock that went back by a month.
  std::vector<std::uint64_t> times;
  for (std::uint64_t day = 0; day < 10; ++day) times.push_back(kStart + day * kDay + kNight);
  const auto behind = ckgit::settleBackupDates(setsAt(times), kStart - 30 * kDay, false);
  require(behind.renames.empty() && contains(behind.doubt, "20260114T030000Z") && contains(behind.doubt, "20251206T000000Z"),
          "a clock that may be wrong changes no name, and both times are told: " + behind.doubt);

  // The same days of another year, made while the clock was ahead.
  std::vector<std::uint64_t> ahead{kStart + 5 * kDay + kNight};
  for (std::uint64_t day = 0; day < 10; ++day) ahead.push_back(kStart + 3000 * kDay + day * kDay + kNight);
  const auto moved = ckgit::settleBackupDates(setsAt(ahead), kNow, true);
  std::vector<std::uint64_t> expected;
  for (std::uint64_t day = 10; day < 20; ++day) expected.push_back(kStart + day * kDay + kNight);
  require(moved.doubt.empty() && targets(moved) == expected, "with the right time they move to the days before today, in their order");

  // One of them, made on the day after the last sound one, moves to today.
  const auto one = ckgit::settleBackupDates(setsAt({kStart + 19 * kDay + kNight, kStart + 3000 * kDay}), kNow, true);
  require(targets(one) == std::vector<std::uint64_t>{kStart + 20 * kDay}, "yesterday is taken, so it is of today");
  const auto evening = ckgit::settleBackupDates(setsAt({kStart + 19 * kDay + kNight, kStart + 3000 * kDay + 23 * 3600}), kNow, true);
  require(targets(evening) == std::vector<std::uint64_t>{kNow - 1}, "but not later than now");

  // Rotation keeps one backup of a day. Three days that would become two are
  // left alone, even with the right time.
  const auto crowded = ckgit::settleBackupDates(
      setsAt({kStart + 19 * kDay + kNight, kStart + 3000 * kDay, kStart + 3001 * kDay, kStart + 3002 * kDay}), kNow, true);
  require(crowded.renames.empty() && !crowded.doubt.empty(), "no two days become one");
}

// Rotation by the names that are there now, whatever they were before.
std::vector<std::string> daily(const Server& server, std::uint64_t first, std::uint64_t count) {
  for (std::uint64_t day = 0; day < count; ++day) {
    require(ckgit::runScheduledBackup(server.schedule(first + day * kDay)), "a daily backup succeeds");
  }
  return setNames(server.backups);
}

void testClockBehind(const fs::path& scratch) {
  Server server(scratch / "behind");
  server.create("alpha");
  const auto copies = privateDirectory(server.root / "copies");
  const auto before = daily(server, kStart, 10);
  require(before.size() == 7, "seven days are kept");

  // A power cut; the clock starts a month earlier and no time server answers.
  const auto run = [&](std::uint64_t time, std::optional<bool> synchronised, bool trust = false) {
    auto schedule = server.schedule(time);
    schedule.settings.copy_to = copies.string();
    schedule.clock_synchronised = [synchronised] { return synchronised; };
    schedule.trust_clock = trust;
    return ckgit::runScheduledBackup(schedule);
  };
  const auto wrong = kStart - 30 * kDay;
  for (std::uint64_t day = 0; day < 4; ++day) require(run(wrong + day * kDay, day % 2 == 0 ? std::optional<bool>(false) : std::nullopt), "backups go on");
  auto now = setNames(server.backups);
  require(now.size() == before.size() + 4 && std::equal(before.begin(), before.end(), now.begin()), "all earlier backups are there, with their names");
  std::set<std::uint64_t> days;
  for (const auto& name : now) days.insert(*ckgit::parseBackupSetName(name) / kDay);
  require(days.size() == now.size(), "each new backup counts as a day of its own");
  require(setNames(copies).size() == 4 && setNames(copies).back() == now.back(), "the second copy keeps all of its backups as well");

  auto status = ckgit::loadBackupStatus(server.state);
  require(!status.backup.failing() && !status.copy.failing() && !status.clock_doubt.empty(), "that nothing is removed is on record");
  ckgit::ServerDoctorOptions options;
  writeFile(server.root / "server.ini", "schema_version=1\nrepo_root=" + server.repos.string() + "\nstate_root=" + server.state.string() +
                                            "\ncontrol_socket=" + (server.root / "s").string() + "\nbackup_root=" + server.backups.string() + "\n");
  options.config_path = server.root / "server.ini";
  options.now_epoch_seconds = wrong + 4 * kDay;
  const auto finding = [&] {
    for (const auto& check : ckgit::runServerDoctor(options).checks) if (check.id == "backup.clock") return check.message + check.remediation;
    return std::string{};
  };
  require(contains(finding(), "No backup is removed") && contains(finding(), "--trust-clock"), "the doctor tells: " + finding());

  // Backups of a version that left no such note, looked at with the old time.
  auto later = status;
  later.clock_doubt.clear();
  later.backup.success_at = kStart + 9 * kDay;
  ckgit::saveBackupStatus(server.state, later);
  require(contains(finding(), "later than the clock says"), "a last backup from the future is a finding too: " + finding());
  ckgit::saveBackupStatus(server.state, status);

  // The time server answers again: everything is as before.
  require(run(kStart + 15 * kDay, true), "the next backup succeeds");
  options.now_epoch_seconds = kStart + 15 * kDay + 60;
  status = ckgit::loadBackupStatus(server.state);
  now = setNames(server.backups);
  require(status.clock_doubt.empty() && now.back() == ckgit::backupSetName(kStart + 15 * kDay) && finding().empty(), "the doubt is over");
  require(now.size() == 8 && setNames(copies).size() == 5, "and rotation goes on");
}

void testClockAhead(const fs::path& scratch) {
  Server server(scratch / "ahead");
  server.create("alpha");
  const auto copies = privateDirectory(server.root / "copies");
  const auto run = [&](std::uint64_t time, std::optional<bool> synchronised, bool trust = false) {
    auto schedule = server.schedule(time);
    schedule.settings.copy_to = copies.string();
    schedule.clock_synchronised = [synchronised] { return synchronised; };
    schedule.trust_clock = trust;
    return ckgit::runScheduledBackup(schedule);
  };
  require(run(kStart, true), "a backup with the right time succeeds");
  // Three days with a clock in another year.
  for (std::uint64_t day = 0; day < 3; ++day) require(run(kStart + (3000 + day) * kDay, std::nullopt), "nothing tells that this clock is wrong");
  require(run(kStart + 4 * kDay, std::nullopt) && setNames(server.backups).size() == 5 && setNames(copies).size() == 5 &&
              !ckgit::loadBackupStatus(server.state).clock_doubt.empty(),
          "back at the right time, nothing is removed before somebody confirms it");
  require(ckgit::loadBackupStatus(server.state).backup.success_at == kStart + 4 * kDay, "a success has the time of the clock");
  require(run(kStart + 5 * kDay, std::nullopt, true), "the administrator confirms the clock");
  const std::vector<std::string> expected{"20260105T000000Z", "20260106T000000Z", "20260107T000000Z", "20260108T000000Z", "20260109T000000Z", "20260110T000000Z"};
  require(setNames(server.backups) == expected && setNames(copies) == expected, "every backup has a day of its own, here and in the second copy");
  const auto status = ckgit::loadBackupStatus(server.state);
  require(status.clock_doubt.empty() && status.backup.success_set == expected.back() && status.verified_at <= kStart + 5 * kDay, "the record is of today");
  for (const auto& name : setNames(copies)) ckgit::verifyBackup(copies / name, ckgit::BackupCheck::kFull, false);

  // A failure that was recorded in another year must not outlive it.
  auto recorded = status;
  recorded.backup.failure_at = kStart + 3000 * kDay;
  ckgit::saveBackupStatus(server.state, recorded);
  require(run(kStart + 6 * kDay, true), "a backup succeeds");
  const auto after = ckgit::loadBackupStatus(server.state).backup;
  require(!after.failing() && after.success_at == kStart + 6 * kDay, "a success is a success, and is not dated later than it was");
}

}  // namespace

void testBackupClock() {
  const Scratch scratch("clock");
  testDates();
  testClockBehind(scratch.path());
  testClockAhead(scratch.path());
}
