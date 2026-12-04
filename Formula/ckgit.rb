# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Homebrew formula for the ckgit client.  This repository doubles as a tap:
#   brew tap cklukas/ck-git-hosting https://github.com/cklukas/ck-git-hosting
#   brew install ckgit            # released source archive, checksum verified
#   brew install --HEAD ckgit     # current master branch
# The release workflow rewrites url, sha256, homepage, and head after every
# tagged release to keep them pointed at that release's real source archive.
class Ckgit < Formula
  desc "Client for a private, local-first ck-git-hosting Git server"
  homepage "https://github.com/cklukas/ck-git-hosting"
  url "https://github.com/cklukas/ck-git-hosting/releases/download/v0.11.0/ck-git-hosting-0.11.0-source.tar.gz"
  sha256 "3ef46ec4e152d48df337e85910f6eea7d08b9b69583c6e85a3b125de38feb465"
  license "MIT"
  head "https://github.com/cklukas/ck-git-hosting.git", branch: "master"

  depends_on "cmake" => :build

  def install
    # Build products never land in the source tree by default; the formula
    # picks its own build root beneath Homebrew's temporary build path.
    # `client` also builds ckdocs, the documentation-site generator, so a
    # docs site can be previewed without a server installation. The release
    # source archive carries the pinned ckplots sources ckdocs builds on
    # (third_party/ckplots/source); a --HEAD build fetches that commit.
    system "make", "BUILD_ROOT=#{buildpath}", "BUILD_DIR=#{buildpath}/build", "client"
    bin.install "build/bin/ckgit"
    bin.install "build/bin/ckdocs"
    if File.exist?("third_party/libarchive/COPYING")
      (pkgshare/"licenses/libarchive").install "third_party/libarchive/COPYING", "third_party/libarchive/SOURCE-NOTICES.txt"
    end
  end

  test do
    assert_match "ckgit scan", shell_output("#{bin}/ckgit scan --help")
    assert_match "ckdocs", shell_output("#{bin}/ckdocs --version")
  end
end
