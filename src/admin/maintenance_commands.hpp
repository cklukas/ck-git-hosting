// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <optional>
#include <ostream>

// The commands that look after a running server: scheduled backups, the check
// of repositories, deleted branches and tags, and the repository root.
// std::nullopt when the arguments name none of them.
std::optional<int> maintenanceCommand(int argc, char* argv[]);
void maintenanceUsage(std::ostream& output);
