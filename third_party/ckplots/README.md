# Pinned ckplots

ckdocs renders Mermaid diagrams, XY charts and heatmaps with
[ckplots](https://github.com/cklukas/ckplots), a C++20 library by the same
author under the same MIT license (`LICENSE` here is its license file,
verbatim; it is identical to this project's `LICENSE`). ckplots is a build
dependency at one pinned commit, not a copy in this repository.

- Repository: https://github.com/cklukas/ckplots.git
- Commit: `cc13f6dbdeec6c18741f6edc53927e6406709bfe` (ckplots 0.1.0 plus the
  Windows catch-handler fix)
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

## Known gaps of the pinned commit

- **Range bounds.** The parsers of the diagram engine copy this project
  embedded before refused packet bit positions above 65535, more than 1024
  packet rows or `bitsPerRow` outside 1–1024, block column counts and spans
  above 1024, Gantt dates outside the years 1–9999 and timespans above 3650
  days, and graphs above 1024 nodes, 4096 edges, 128 clusters or 16384 routing
  points. The pinned ckplots has none of these bounds; some of those inputs do
  not finish with it (`packet-beta` with `0-2147483647`, a Gantt task of
  `100000000000d`). The test case "ckdocs refuses numeric ranges the diagram
  parsers must bound" is skipped until the pin moves to a commit that has
  them; then set `kPinnedCkplotsBoundsRanges` in `tests/mermaid/test_ckdocs.cpp`.
- **MSVC.** `base/src/format.cpp` parses decimals with `newlocale` and
  `strtod_l`, which the Microsoft C runtime does not have (the copy this
  project embedded used `_create_locale` and `_strtod_l` on Windows). Unless
  `CWORKS_HAS_FP_FROM_CHARS` is defined, which ckplots' own build never does,
  that path is the only one. The CMake build therefore defines it for
  `ckplots_base` under MSVC, whose `std::from_chars` parses doubles correctly
  rounded, as `strtod_l` does elsewhere. Drop that definition once ckplots
  handles MSVC itself.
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
