# Building Seastar {#app:building-seastar}

[Chapter](#ch:getting-started) showed the usual way to build Seastar:
install its dependencies with `install-dependencies.sh`, configure it
with `configure.py`, build it with `ninja` and install it. This appendix
covers the rest. It explains what `configure.py` really does, and its
other options. It shows how to build Seastar with CMake directly, how to
use Seastar without installing it, and how to build with DPDK or in a
container. It tries Seastar as a C++ module, and ends with the pitfalls
we met while building Seastar for this book.

## What `configure.py` does {index="`configure.py`"}

Seastar is built in one of five [*build modes*]{index="build modes"},
which differ in how much the compiler optimizes and how much the code
checks itself. [Chapter](#ch:getting-started) introduced the first
four, and [chapter](#ch:testing) the fifth, `fuzz`:

| Mode | Use it for | CMake build type | Library |
|---|---|---|---|
| `release` | production, and measuring performance | `RelWithDebInfo` | static, `libseastar.a` |
| `dev` | the edit, compile and test cycle | `Dev` | shared, `libseastar.so` |
| `debug` | finding bugs, and debugging with gdb | `Debug` | shared, `libseastar.so` |
| `sanitize` | finding bugs in larger tests | `Sanitize` | static, `libseastar.a` |
| `fuzz` | fuzz testing | `Fuzz` | static, `libseastar.a` |

`configure.py` is a thin wrapper around CMake. For each mode, it runs
CMake once, in a build directory of its own, `build/MODE`, gives CMake
the mode as its [*build type*]{index="CMake!build type" .main}, the
table's third column, and translates its own options into CMake
variables.

`Dev`, `Sanitize` and `Fuzz` are build types that Seastar's CMake files
define; the other two are CMake's own. The `fuzz` mode builds Seastar
for [*fuzz testing*]{.index} with LLVM's libFuzzer, which feeds a
program random inputs to look for crashes. It needs Clang. Seastar uses
it for its own fuzz tests, and [chapter](#ch:testing) used it to fuzz
Shoal.

Two details of this table matter in practice:

- **Without `--mode`, `configure.py` configures all five modes,** each
  in its own directory, and `ninja -C build/MODE` then builds whichever
  one you need, without configuring again. That's usually the most
  convenient. Naming a single mode is only a little faster, since each
  mode is configured separately, and its dependencies are cooked
  separately too, if needed. [Cooking]{index="cooking dependencies"} a
  dependency, as we saw in [chapter](#ch:getting-started), means
  downloading a known-good version of it and building it as part of
  Seastar's build.
- **The `dev` and `debug` modes build Seastar as a shared library.** A
  program linked with it must find `libseastar.so` when it starts. A
  program built with CMake gets the library's directory built into it (an
  [*rpath*]{.index .main}), but one built with `pkg-config` doesn't, and fails to start
  with "libseastar.so: cannot open shared object file" until
  `LD_LIBRARY_PATH` names the directory.

### The other options {index="`configure.py`!options of"}

[Chapter](#ch:getting-started) used `--mode`, `--prefix`, `--compiler`,
`--c++-standard`, `--cook` and `--without-tests`, `--without-apps` and
`--without-demos`. `./configure.py --help` lists the rest. These are the
ones worth knowing:

| Option | Effect |
|---|---|
| `--c-compiler CC` | The C compiler, for the few dependencies written in C, such as DPDK. Give it with `--compiler` (for example `--compiler clang++ --c-compiler clang`). |
| `--cflags`, `--ldflags` | Extra flags for compiling and linking Seastar. |
| `--optflags` | Extra flags for the `release` mode only, such as `-march=native`. |
| `--compiler-cache` | `auto` (the default) uses sccache, or else ccache, when installed; `none` disables it. A cache makes rebuilding Seastar after switching branches much faster. |
| `--build-root DIR` | Build in `DIR/MODE` instead of `build/MODE`, so that several configurations, say with GCC and with Clang, can live in one source tree. |
| `--compile-commands-json` | Write `compile_commands.json`, which editors that use clangd need in order to understand the code. |
| `--split-dwarf` | Keep debugging information out of the object files, which makes linking faster. |
| `--api-level N` | Which version of Seastar's API to compile, for applications that haven't caught up with a change yet. [Chapter](#ch:upgrading-seastar) explains API levels. |
| `--scheduling-groups-count N` | The maximum number of scheduling groups ([chapter](#ch:scheduling-groups)), 16 by default. |
| `--enable-io_uring`, `--disable-io_uring` | Whether to include the `io_uring` reactor backend ([chapter](#ch:how-seastar-runs-your-code)). By default, it's included when `liburing` is installed. |
| `--enable-dpdk` | Include DPDK; see below. |
| `--disable-gnutls`, `--disable-openssl` | Which libraries for TLS and cryptography to build in. By default, Seastar builds in each of GnuTLS and OpenSSL that is installed, and needs at least one. |
| `--disable-hwloc` | Don't use [hwloc]{index="hwloc"}, the library that tells Seastar which cores and memory belong to which processor socket. |
| `--disable-lttng` | Don't include the LTTng tracepoints for tracing I/O. |
| `--enable-task-backtrace` | Record a backtrace wherever a continuation is made or a `seastar::thread` waits, so that the backtraces Seastar prints, for example of an exception, show where each task waiting for the current one came from. Slower; for debugging. |
| `--enable-alloc-failure-injector` | Let tests make memory allocations fail on purpose, to test the code that handles failure ([chapter](#ch:memory)). It's on by default in `dev` mode. |
| `--enable-debug-shared-ptr` | Check that a `shared_ptr` or `lw_shared_ptr` is only used on the shard that created it ([chapter](#ch:object-lifetime)). It's on by default in `debug` and `sanitize` modes. |
| `--heap-profiling` | Support sampling where memory is allocated ([chapter](#ch:memory)). |
| `--enable-unused-result-error` | Make ignoring a `[[nodiscard]]` result, such as a future, an error rather than a warning. |
| `--enable-cxx-modules` | Also build Seastar as a C++ module; see below. |

## Building with CMake directly {index="CMake!building Seastar with"}

`configure.py` is a convenience: anything it does, CMake can do directly.
That's useful when an IDE runs CMake itself, or when Seastar is built as
part of a larger CMake project. The mode becomes `CMAKE_BUILD_TYPE`, and
the other options become CMake variables, most of them named `Seastar_`
followed by the option's name: `--enable-dpdk` is `-DSeastar_DPDK=ON`,
`--without-tests` is `-DSeastar_EXCLUDE_TESTS_FROM_ALL=ON`, and so on.
(`--c++-standard=23` is an exception: it becomes CMake's own
`-DCMAKE_CXX_STANDARD=23`.) For example, this configures a release build
with Clang, run in Seastar's source directory:

```
$ cmake -S . -B build/rel -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DCMAKE_CXX_COMPILER=clang++ -DSeastar_API_LEVEL=10 \
      -DCMAKE_INSTALL_PREFIX=$HOME/seastar-install
$ ninja -C build/rel
```

One of CMake's defaults differs from `configure.py`'s: `configure.py`
builds the `dev` and `debug` modes as shared libraries by setting
`BUILD_SHARED_LIBS`, while CMake builds a static library unless you give
`-DBUILD_SHARED_LIBS=ON` yourself.

Unlike `configure.py`, CMake doesn't download and build missing
dependencies by itself. Either install them all from
your distribution, or build the missing ones yourself and add their
directory to `CMAKE_PREFIX_PATH`, or use [`cooking.sh`]{index="cooking dependencies!`cooking.sh`"}, the script that
`configure.py` uses for `--cook`. It builds the dependencies that `-i`
names, in the build directory that `-d` names, and then runs CMake with
them and with the options after `--`:

```
$ ./cooking.sh -i c-ares -d build/rel -t RelWithDebInfo -- \
      -DCMAKE_CXX_COMPILER=clang++ -DSeastar_API_LEVEL=10
$ ninja -C build/rel
```

One more thing to know about CMake: it remembers the libraries it found,
in the build directory's `CMakeCache.txt`. If it found the wrong version
of a library, running `cmake` again with a different
`CMAKE_PREFIX_PATH` doesn't make it look again. To make it look again,
delete that file, here `build/rel/CMakeCache.txt`, before running
`cmake`, or give `cmake` the `--fresh` option (in CMake 3.24 and
later), which does the same.
There's no need to delete the whole build directory, which would also
delete the dependencies that `cooking.sh` built there. The same goes for
running `configure.py` again: delete `build/MODE/CMakeCache.txt` first.

## Using Seastar without installing it {index="Seastar!using without installing"}

An application doesn't have to use an installed Seastar. It can use
Seastar straight from Seastar's build directory, or build Seastar as
part of its own build.

### From Seastar's build directory

The build directory has a [`seastar.pc`]{index="`pkg-config`!`seastar.pc`"} of its own, and a CMake package
file, so both ways of building a program from
[chapter](#ch:getting-started) work with it. Here `$SEASTAR` is the
directory of Seastar's source. With `pkg-config`, name the file:

```
$ g++ -O2 hello.cc -o hello \
      $(pkg-config --cflags --libs --static $SEASTAR/build/release/seastar.pc)
```

With CMake, tell `find_package()` where to look: in the build directory
and in the dependencies that `--cook` built, as for an installed Seastar, and also in
Seastar's own CMake scripts, which find Seastar's other dependencies (an
installed Seastar has copies of them, but the build directory doesn't):

```
$ cmake -S . -B build -G Ninja \
      -DCMAKE_PREFIX_PATH="$SEASTAR/build/release;$SEASTAR/build/release/_cooking/installed" \
      -DCMAKE_MODULE_PATH=$SEASTAR/cmake
```

This is handy while you change Seastar itself: rebuild it, and rebuild
your program, with no installing in between.

### As part of your own build

An application can keep Seastar as a git submodule, as
[chapter](#ch:getting-started) suggests. To add it to the application's
repository, in a directory `seastar/`:

```
$ git submodule add https://github.com/scylladb/seastar.git seastar
```

Such an application can make Seastar part of its own CMake build, with
`add_subdirectory()`. Then a single `cmake` and a single build compile
both, with the same compiler and flags:

```cmake
cmake_minimum_required(VERSION 3.13...3.30)
project(shoal LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "The build type" FORCE)
endif()

# Seastar, from the git submodule in seastar/, built as part of this project.
set(Seastar_API_LEVEL 10 CACHE STRING "Seastar's API level")
add_subdirectory(seastar)

add_executable(shoal main.cc)
target_link_libraries(shoal PRIVATE Seastar::seastar)
```

When Seastar is built this way, as part of another project, it doesn't
build its tests, demos, applications or documentation unless asked to,
and doesn't install itself. Set any other `Seastar_` options before
`add_subdirectory()`, as this file sets the API level. Seastar's
dependencies must be available as when building Seastar alone: for
example, on Fedora 44, give `cmake` the directory of a c-ares that
`--cook` built, in `CMAKE_PREFIX_PATH`. ScyllaDB's CMake build includes Seastar this way.

## Pitfalls {index="building Seastar!pitfalls"}

Building Seastar for this book, on Fedora 44, taught us a few things
that aren't obvious:

- **An installation that uses libraries built by `--cook` isn't
  self-contained.** These libraries stay in Seastar's build directory, under
  `build/MODE/_cooking/installed`; installing Seastar doesn't copy them,
  and the installed `seastar.pc` refers to them where they are. So don't
  delete Seastar's build directory, and give CMake both directories in
  `CMAKE_PREFIX_PATH`, as [chapter](#ch:getting-started) did.
- **The flags are the compiler's.** `pkg-config --cflags seastar`
  includes options that only the compiler that built Seastar accepts.
  Building a program with the other compiler fails.
- **Memory.** Seastar's source files are heavy with templates, and a
  single compiler process can take about a gigabyte of memory. `ninja` runs as many in
  parallel as the machine has cores, plus two; on a machine with many
  cores and not much memory, give it a lower `-j`.

## Building with DPDK {index="DPDK"}

[Chapter](#ch:networking) explains Seastar's own TCP stack, which can
drive a network card directly through DPDK, bypassing the kernel.
Seastar carries its own copy of DPDK, as a git submodule in `dpdk/`.
To build with it, fetch the submodule, and enable DPDK:

```
$ git submodule update --init dpdk
$ ./configure.py --mode=release --enable-dpdk
$ ninja -C build/release
```

`configure.py` builds DPDK from that copy, as it builds the libraries
that `--cook` names, for the processor
that `--dpdk-machine` names, by default the one you are building on, and
then `ninja` builds Seastar with it. Every program built with this Seastar
can use DPDK: its `--help-seastar` lists `--dpdk-pmd` and other DPDK
options. But it uses DPDK only when it runs with `--dpdk-pmd`, and with
the native network stack, and that also needs a network card that DPDK
supports, set up for it, as [chapter](#ch:networking) explains. (We built
Seastar with DPDK, and ran programs built with it, but not with DPDK
itself: our laptop has no network card that Seastar's DPDK code was
made for, and as [chapter](#ch:networking) explains, we don't recommend
DPDK anyway.) Seastar's
`README-DPDK.md` explains how to use a DPDK of your own instead.

## Building in a container {index="Docker"}

You can build Seastar in a container, and then not care whether your
own system has what Seastar needs to build: you don't have to install
Seastar's dependencies, or build them with `--cook`. Seastar's source includes a Dockerfile,
`docker/dev/Dockerfile`, which describes a container with everything
needed to build Seastar: Ubuntu 26.04, the release on which Seastar's
automatic tests build and test it, with GCC 15 and 16, Clang 21 and 22, and the
dependencies that `install-dependencies.sh` installs. Your own system
needs only Docker. Build the container image once, in Seastar's source
directory, and then run `configure.py` and `ninja` in a container, with
the source directory mounted inside it, and as your own user, so that
the files it builds belong to you:

```
$ docker build -t seastar-dev -f docker/dev/Dockerfile .
$ docker run --rm -u $(id -u):$(id -g) \
      -v $PWD:/seastar -w /seastar \
      seastar-dev ./configure.py --mode=release
$ docker run --rm -u $(id -u):$(id -g) \
      -v $PWD:/seastar -w /seastar \
      seastar-dev ninja -C build/release
```

Building the image takes a while, since it downloads Ubuntu, the
compilers and Seastar's dependencies, but it's needed only once.
The Seastar built this way is linked with the container's libraries, so
build your programs in the container too, and run them there. For
example, to build Shoal from Seastar's build directory, as in "From
Seastar's build directory" above, mount Shoal's source directory, here
`$SHOAL`, as well:

```
$ docker run --rm -u $(id -u):$(id -g) \
      -v $PWD:/seastar -v $SHOAL:/shoal -w /shoal \
      seastar-dev cmake -S . -B build -G Ninja \
          -DCMAKE_PREFIX_PATH=/seastar/build/release \
          -DCMAKE_MODULE_PATH=/seastar/cmake \
          -DSEASTAR_JSON2CODE=/seastar/scripts/seastar-json2code.py
$ docker run --rm -u $(id -u):$(id -g) \
      -v $PWD:/seastar -v $SHOAL:/shoal -w /shoal \
      seastar-dev ninja -C build
```

Shoal's `CMakeLists.txt` looks for `seastar-json2code.py` in an
installed Seastar's `bin` directory, so with a build directory,
`SEASTAR_JSON2CODE` names the script in Seastar's source. Then run
Shoal, with `-p` to make its port reachable from outside the container,
and with `-it`, so that Ctrl-C stops it:

```
$ docker run --rm -it -u $(id -u):$(id -g) -p 6379:6379 \
      -v $SHOAL:/shoal -w /shoal \
      seastar-dev build/shoal -c2 -m1G
```

Shoal keeps its data in `/shoal/shoal-data`, which is in `$SHOAL` on
your own system, so the data outlives the container. In the container,
Seastar logs a few warnings, such as "unable to mbind shard memory",
because Docker's default security profile forbids some system calls;
the program runs anyway.
`doc/building-docker.md` shows a shell function that shortens these
commands. On a system with SELinux, such as Fedora, a container can't
read a mounted directory unless you add `:z` to the `-v` option, which
relabels the directory for containers, or run the container with
`--security-opt label=disable`.

## Seastar as a C++ module {index="modules, C++"}

C++20 added *modules*, a replacement for `#include`. Instead of
compiling all of Seastar's headers again in every source file, the
compiler compiles them once into a *module*, and a source file that says
`import seastar;` loads the result. Since Seastar's headers are large,
this could make compiling programs much faster.

Seastar can be built as a module, with `--enable-cxx-modules` (or
`-DSeastar_MODULE=ON` with CMake, which needs CMake 3.26 or later and
C++20 or later). But the support is experimental: it is off by default,
Seastar's own automatic tests build only one small demonstration program
with it, and only with Clang, and we know of no application that uses
it. Every program in this book uses `#include`. To find out whether
modules are worth trying, we built Seastar as a module (from its main branch
of November 2026), and built Shoal version 1 with `import seastar;`
instead of its `#include`s.

**With Clang 22, it works,** with some adjustments:

- **Include what Seastar's module doesn't export.** A program that
  imports Seastar still needs some standard headers itself: `<coroutine>`
  to define coroutines, and `<functional>` to pass a lambda to
  `app_template::run()`. Include them, and the program's other headers,
  before `import seastar;`.
- **With CMake,** you need CMake 3.28 or later, the first version that
  can use a module from an installed package. CMake compiles Seastar's
  module once more, in your program's build directory, with the options
  that Seastar's package gives it.
- **With `pkg-config`,** use the compiled module that installing Seastar
  puts in `lib64/cxx/bmi/seastar.pcm`, by adding
  `-fmodule-file=seastar=PATH/seastar.pcm`. Clang refuses to use it
  unless the program is compiled with exactly the options it was compiled
  with: with `-std=gnu++23` (not `c++23`), and without `-pthread`, which
  `pkg-config --cflags` gives but is needed only for linking.

The result passed all of Shoal's tests, and compiling each of Shoal's
files took 40% to 50% less time than with `#include`, and 10% to 25%
less memory. With CMake, there is also a cost that `#include` doesn't
have: as we saw above, CMake first compiles Seastar's module in the
program's build directory, and that took 7.5 seconds, about as long as
the whole clean build of Shoal with `#include`. Shoal has only three
files, so the savings didn't cover that cost: a clean build with modules
took 15 seconds instead of 7. But the module is compiled once per build
directory, while the savings come with every file, so a program with
dozens or hundreds of source files, which is where build times hurt,
would come out well ahead. With `pkg-config`, there is no such cost,
since the program uses the module that Seastar's installation already
compiled.

**With GCC 16, it doesn't work yet.** Seastar itself builds as a module,
but a program that imports it doesn't compile: GCC doesn't find, through
the module, how a coroutine that returns a Seastar `future` works. We
reproduced that last problem in a tiny program without Seastar, which
Clang compiles and GCC doesn't.[^gcc-modules]

[^gcc-modules]: We found no GCC bug report about exactly this. The
    closest, <https://gcc.gnu.org/bugzilla/show_bug.cgi?id=122609>, is
    about GCC not finding standard library names, such as
    `std::coroutine_traits`, that code needs where it is used, and says
    that a complete fix is planned for GCC 17.

So modules are a promising way to build large Seastar programs faster,
but not yet a practical one. If build times matter to you, they are
worth trying with Clang; check the state of Seastar's support first,
since it may have improved since we wrote this.
