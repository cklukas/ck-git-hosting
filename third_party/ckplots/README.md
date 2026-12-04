# Pinned ckplots

ckdocs renders Mermaid diagrams, XY charts and heatmaps with
[ckplots](https://github.com/cklukas/ckplots), a C++20 library by the same
author under the same MIT license (`LICENSE` here is its license file,
verbatim; it is identical to this project's `LICENSE`). ckplots is a build
dependency at one pinned commit, not a copy in this repository.

- Repository: https://github.com/cklukas/ckplots.git
- Commit: `1ad31230b5458122222051bfbfa6faff624aa2e4` (ckplots 0.1.0 with the
  Windows catch-handler fix, the input bounds and MSVC support)
- Pin, fetch and checks: `ckplots.cmake`, used by both the Make and the CMake
  build.

Only `ckdocs` and the two diagram test programs link ckplots
(`ckplots::ckplots` in CMake; the Make build compiles the same sources with
this project's compiler and flags, plus `-ffp-contract=off`, which the
byte-identical SVG output needs). `src/ckdocs/mermaid.cpp` is the ckdocs
adapter: it bounds source size, line count, SVG size and canvas dimensions,
refuses unsafe link URLs, and renders each diagram in light and dark.

## Where the source comes from

Both builds take the first of:

1. `CKPLOTS_DIR`: a make variable, a CMake cache variable, or an environment
   variable naming a ckplots source tree;
2. `third_party/ckplots/source`: the pinned snapshot a source archive carries
   (never committed; `.ckplots-commit` in it records the commit, which must be
   the pin);
3. a sibling checkout, `../ckplots` or `../../ckplots` beside this project;
4. a fetch of the pinned commit from `CKPLOTS_URL` (default: the repository
   above) into `BUILD_DIR/_deps/ckplots-src` (Make) or
   `<build>/_deps/ckplots-src` (CMake). Git fetches exactly that commit by its
   hash; the build then checks that the checkout is that commit, and reuses it
   while it still is.

A checkout found by 1 or 3 is checked as well. A different commit or local
changes give a warning, and the build goes on with it: that is how a ckplots
change is tried here before the pin moves. With `CKPLOTS_REQUIRE_PIN=ON`
anything but the clean pinned commit is an error; this project's own CI sets
it.

```sh
# A local ckplots checkout
make BUILD_DIR=… CKPLOTS_DIR=$HOME/src/ckplots all check
cmake -S . -B "$build" -DCKPLOTS_DIR=$HOME/src/ckplots

# The pinned commit from another copy of the repository
make BUILD_DIR=… CKPLOTS_URL=ckgit@rpi4:ckplots.git all
```

A `local.mk` (see `local.mk.example`) can set `CKPLOTS_DIR` for one checkout.

## Builds without a network

- **Source archives.** `cmake -DCKPLOTS_EXPORT_TO=<dir> -DCKPLOTS_FETCH_DIR=<scratch> -P third_party/ckplots/ckplots.cmake`
  writes the pinned commit's files, exactly as committed, to `<dir>`, taken
  from `CKPLOTS_DIR`, a sibling checkout or a fetch; any Git repository that
  contains the commit will do. The self-hosted CI's package step writes them to
  `third_party/ckplots/source` before it packs `ck-git-hosting-src.tar.gz`, and
  the GitHub release workflow does the same for
  `ck-git-hosting-VERSION-source.tar.gz`, which Homebrew builds from. Both
  archives therefore build with no network, like the bundled libarchive.
- **Self-hosted CI** (Linux build, Debian packages, Windows installers). The
  sandbox has no network. `.ckgit/ci.yml` declares ckplots as a sister project
  pinned to the same commit, so the runner places it at `../ckplots`, and sets
  `CKPLOTS_REQUIRE_PIN`. `packaging/windows/build-ci.cmake` passes the sister
  as `CKPLOTS_DIR`.
- **GitHub Actions** fetch the pinned commit from GitHub.
- **Debian packages** are made from a finished build directory
  (`packaging/build-deb.sh`) and need nothing more.

Binary packages install no separate ckplots notice: its copyright line and
license text are those of this project's `LICENSE`, which every package
carries.

## Tests

`make check` (`test-mermaid`) and CTest run two programs:

- `ckdocs-mermaid-tests` (`tests/mermaid`): the ckdocs adapter: all catalogue
  types in both colour schemes, input bounds, link and markup escaping.
- `ckplots-tests` (CTest: `ckplots`): ckplots' own suite from the pinned
  source, its byte-exact SVG goldens included, built with this project's
  compiler. It replaces the copies of those tests this project used to carry.

## Differences from the earlier embedded copy

- **Empty flowcharts.** `flowchart TD` with no nodes renders an empty picture;
  the earlier copy refused it ("flowchart: no nodes"). This is a deliberate
  ckplots change and covered by its own tests.

## Updating the pin

1. Change `CKGIT_CKPLOTS_COMMIT` in `ckplots.cmake` and the `ckplots` sister's
   `ref` in `.ckgit/ci.yml` together; the commit must be reachable on GitHub
   and on the CI server.
2. Update the commit above and, if the license changed, `LICENSE`.
3. Run `make … all check` and the CMake build with CTest, with the new commit
   checked out at `CKPLOTS_DIR` or fetched.
4. Record the change in `CHANGES.md`.
