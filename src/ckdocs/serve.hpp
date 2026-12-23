// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ckdocs {

// The files and directories a build read, for the rebuild on change. A tree
// is watched with every file below it, except hidden names (so `.git`) and
// the sites ckdocs writes, which carry a marker: a build must never set off
// the next one, wherever its output lies.
struct WatchSet {
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> trees;
};

// Whether a preview answers to a request's Host header. Only the names of
// this machine count: a web page elsewhere can let its own name lead to
// 127.0.0.1, and its reader's browser would then hand it the drafts served
// here. A request without the header does not come from a browser.
bool isPreviewHost(std::string_view host);

// Serves `site` on 127.0.0.1:`port` (0 = a port the system chooses) until
// `stop` answers true, and says on standard output which one it is
// ("ckdocs: serve ready on <port>"). No connection waits for another one:
// all are read and written as they become ready, each with a deadline.
//
// With `rebuild`, the files `watch` names are looked at between requests --
// ten times a second for a small tree, every two seconds for a huge one --
// and once a change has held still for one look, `rebuild` is called. It may
// change `watch`, and answers its error or "". The open pages are told what
// changed.
void serve(const std::filesystem::path& site, unsigned short port, const std::function<std::string()>& rebuild,
           const WatchSet& watch, const std::function<bool()>& stop);

}  // namespace ckdocs
