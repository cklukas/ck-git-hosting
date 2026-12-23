// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <sys/types.h>

namespace ckgit::native {

// The exclusive build account as the account database shows it.
struct BuildAccount {
  std::string name;
  uid_t uid = 0;
  gid_t gid = 0;
  std::string shell, home, real_name;
};

enum class BuildAccountState {
  kIntact,
  // Setup's own account, but in another primary group. macOS updates do this:
  // they put every local account from UID 500 on into group 20 (staff).
  kGroupMoved,
  kForeign,  // not the account setup created; its UID must not be used
};

inline std::string buildAccountRealName(const std::string& account) {
  const std::string prefix = "_ckgit_";
  return "ckgit exclusive build slot " + (account.starts_with(prefix) ? account.substr(prefix.size()) : account);
}

// `group_gid` is the number of the group named like the account, 0 without one.
inline BuildAccountState buildAccountState(const BuildAccount& found, const std::string& account, uid_t uid, gid_t gid,
                                           gid_t group_gid) {
  if (found.name != account || found.uid != uid || found.shell != "/usr/bin/false" || found.home != "/var/empty")
    return BuildAccountState::kForeign;
  if (found.gid == gid) return BuildAccountState::kIntact;
  // Only setup writes this name and creates the group of the account's name.
  return found.real_name == buildAccountRealName(account) && group_gid == gid ? BuildAccountState::kGroupMoved
                                                                             : BuildAccountState::kForeign;
}

}  // namespace ckgit::native
