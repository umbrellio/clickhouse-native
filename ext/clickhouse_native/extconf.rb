# frozen_string_literal: true

require "mkmf"
require "fileutils"
require "etc"
require "shellwords"

EXT_DIR = __dir__
VENDOR = File.expand_path("vendor/clickhouse-cpp", EXT_DIR)
# Scope the cmake build dir by target arch so host and cross-compile
# builds don't share a CMakeCache.txt (which burns in absolute paths
# like the host cmake binary).
ARCH = RbConfig::CONFIG["arch"] || "unknown"

# TLS (OpenSSL) is opt-in: with it on, the build needs the OpenSSL headers
# (libssl-dev / openssl-devel) and the resulting .so links libssl/libcrypto
# dynamically. Enable with either
#   CLICKHOUSE_NATIVE_WITH_OPENSSL=1          (env, works under `bundle install`)
#   gem install clickhouse-native -- --with-openssl[=/prefix]
#   bundle config build.clickhouse-native --with-openssl
# The cmake build dir is keyed by the choice, so flipping it never reuses a
# CMakeCache.txt configured for the other setting.
OPENSSL_OPT = with_config("openssl")
OPENSSL_ENV = ENV["CLICKHOUSE_NATIVE_WITH_OPENSSL"].to_s.strip.downcase
OPENSSL_ENV_ON = %w[1 true yes on].include?(OPENSSL_ENV)
WITH_OPENSSL = !(OPENSSL_OPT.nil? || OPENSSL_OPT == false) || OPENSSL_ENV_ON
OPENSSL_PREFIX = OPENSSL_OPT.is_a?(String) ? OPENSSL_OPT : nil
BUILD_DIR = File.expand_path(
  "../../tmp/cpp-build-#{ARCH}#{'-ssl' if WITH_OPENSSL}", EXT_DIR
)

def fatal(msg)
  warn
  warn "=== clickhouse-native build failed ==="
  warn msg.chomp
  warn "===================================="
  warn
  abort "clickhouse-native: cannot build extension"
end

# Bundler `git:` installs don't fetch submodules unless the Gemfile sets
# `submodules: true`, which leaves vendor/clickhouse-cpp empty. When we're
# sitting in a git checkout, fetch it ourselves so the build can proceed
# without every consumer having to remember that flag. Released gems and
# `submodules: recursive` checkouts already have the tree, so this is a no-op
# there.
unless File.exist?(File.join(VENDOR, "CMakeLists.txt"))
  in_git_checkout = system(
    "git", "-C", EXT_DIR, "rev-parse", "--is-inside-work-tree",
    out: File::NULL, err: File::NULL
  )
  if in_git_checkout
    warn "clickhouse-native: vendored clickhouse-cpp is missing; " \
         "running `git submodule update --init --recursive`…"
    system("git", "-C", EXT_DIR, "submodule", "update", "--init", "--recursive")
  end
end

unless File.exist?(File.join(VENDOR, "CMakeLists.txt"))
  fatal <<~MSG
    clickhouse-cpp submodule not found at:
      #{VENDOR}

    Installing from a git source? Bundler skips submodules unless you add
    `submodules: true` to the gem line:

      gem "clickhouse-native", git: "...", submodules: true

    From a manual clone, run:
      git submodule update --init --recursive

    If you see this while installing a released gem from RubyGems, please
    report a bug — the published .gem should bundle the submodule tree.
  MSG
end

# Apply in-tree patches to the vendored clickhouse-cpp before CMake
# configures/builds it. Patches are idempotent: skip any that already
# apply in reverse (meaning they've been applied previously).
PATCHES_DIR = File.expand_path("patches", EXT_DIR)
if Dir.exist?(PATCHES_DIR)
  Dir[File.join(PATCHES_DIR, "*.patch")].each do |patch|
    # -R --check: does the patch apply in reverse? If yes, already applied.
    already_applied = system(
      "patch", "-R", "--dry-run", "-p1", "-s", "-f",
      "-d", VENDOR, "-i", patch,
      out: File::NULL, err: File::NULL
    )
    next if already_applied
    system("patch", "-p1", "-s", "-f", "-d", VENDOR, "-i", patch) or
      fatal("failed to apply patch: #{patch}")
  end
end

unless find_executable("cmake")
  fatal <<~MSG
    CMake is required to build the vendored clickhouse-cpp library
    but was not found on PATH.

    macOS:   brew install cmake
    Ubuntu:  sudo apt-get install -y cmake build-essential
    Alpine:  apk add --no-cache cmake build-base linux-headers

    A precompiled gem for your platform may be available on rubygems;
    if so, just `gem install clickhouse-native` (without a compiler
    tool chain) should pull it. If you're seeing this message, no
    precompiled gem matched your platform and we fell back to source.
  MSG
end

cxx = ENV["CXX"] || RbConfig::CONFIG["CXX"] || "c++"
cc = ENV["CC"] || RbConfig::CONFIG["CC"] || "cc"
unless find_executable(cxx.split.first)
  fatal <<~MSG
    A C++17-capable compiler is required.
    Tried:  #{cxx}

    macOS:   xcode-select --install
    Ubuntu:  sudo apt-get install -y g++
    Alpine:  apk add --no-cache g++
  MSG
end

FileUtils.mkdir_p(BUILD_DIR)
# Tells `rake cpp_rebuild` which build directory this Makefile was configured against.
File.write(File.expand_path("../../tmp/cpp-build-#{ARCH}.dir", EXT_DIR), BUILD_DIR)

darwin_cross = ARCH.include?("darwin") && Dir.exist?("/opt/osxcross")

build_env = {}
configure_args = [
  "cmake",
  "-S", VENDOR,
  "-B", BUILD_DIR,
  "-DCMAKE_C_COMPILER=#{cc.split.first}",
  "-DCMAKE_CXX_COMPILER=#{cxx.split.first}",
  "-DBUILD_SHARED_LIBS=OFF",
  "-DBUILD_BENCHMARK=OFF",
  "-DBUILD_TESTS=OFF",
  "-DWITH_OPENSSL=#{WITH_OPENSSL ? 'ON' : 'OFF'}",
  # clickhouse-cpp v2.6.2 added a distinct Bool column; this gem relies on
  # Bool normalising to UInt8 (see the declared-type handling in client.cpp).
  # Pin the upstream default ON so a future default flip can't break us.
  "-DCH_MAP_BOOL_TO_UINT8=ON",
  "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
  "-DCMAKE_BUILD_TYPE=Release"
]

configure_args << "-DOPENSSL_ROOT_DIR=#{OPENSSL_PREFIX}" if WITH_OPENSSL && OPENSSL_PREFIX

if WITH_OPENSSL && !(OPENSSL_PREFIX || have_header("openssl/ssl.h"))
  fatal <<~MSG
    OpenSSL was requested (CLICKHOUSE_NATIVE_WITH_OPENSSL / --with-openssl)
    but <openssl/ssl.h> was not found.

    Ubuntu/Debian:  sudo apt-get install -y libssl-dev
    Alpine:         apk add --no-cache openssl-dev
    macOS:          brew install openssl@3 and pass --with-openssl=$(brew --prefix openssl@3)
  MSG
end

if darwin_cross
  # osxcross defaults MACOSX_DEPLOYMENT_TARGET to 10.13, but
  # clickhouse-cpp calls std::optional::value() which libc++ marks
  # unavailable below 10.14. Force the deployment target and disable
  # libc++'s availability annotations.
  build_env["MACOSX_DEPLOYMENT_TARGET"] = "10.15"
  darwin_cxxflags = "-mmacosx-version-min=10.15 -D_LIBCPP_DISABLE_AVAILABILITY"
  configure_args << "-DCMAKE_C_FLAGS=#{darwin_cxxflags}"
  configure_args << "-DCMAKE_CXX_FLAGS=#{darwin_cxxflags}"
  # Mach-O static archives need the osxcross ar/ranlib; the host's
  # GNU ar leaves them without a table of contents that Apple's ld
  # can read. cmake resolves relative FILEPATH to CWD, so use the
  # absolute osxcross bindir.
  prefix = cxx.split.first.sub(/-clang\+\+.*\z/, "")
  osxcross_bin = "/opt/osxcross/target/bin"
  configure_args << "-DCMAKE_AR=#{osxcross_bin}/#{prefix}-ar"
  configure_args << "-DCMAKE_RANLIB=#{osxcross_bin}/#{prefix}-ranlib"
end

unless File.exist?(File.join(BUILD_DIR, "CMakeCache.txt"))
  system(build_env, *configure_args) or
    fatal("cmake configure failed. See #{BUILD_DIR}/CMakeFiles/CMakeOutput.log")
end

jobs = ENV.fetch("MAKE_JOBS") { Etc.nprocessors.to_s }
system(build_env, "cmake", "--build", BUILD_DIR, "--parallel", jobs) or fatal("cmake build failed")

inc_dirs = [
  VENDOR,
  File.join(VENDOR, "contrib"),
  File.join(VENDOR, "contrib", "absl"),
]

# Order matters: dependents before dependencies.
# clickhouse-cpp depends on cityhash, lz4, absl, zstd.
lib_files = Dir.glob(File.join(BUILD_DIR, "**", "*.a"))
main, contribs = lib_files.partition { |p| p.include?("libclickhouse-cpp") }
ordered_libs = main + contribs

$CXXFLAGS = "#{$CXXFLAGS} -std=c++17 #{inc_dirs.map { |d| "-I#{d}" }.join(' ')}"
$CPPFLAGS = "#{$CPPFLAGS} #{inc_dirs.map { |d| "-I#{d}" }.join(' ')}"
$LDFLAGS = "#{$LDFLAGS} #{ordered_libs.map(&:shellescape).join(' ')}"

if darwin_cross
  darwin_flags = "-mmacosx-version-min=10.15 -D_LIBCPP_DISABLE_AVAILABILITY"
  $CXXFLAGS = "#{$CXXFLAGS} #{darwin_flags}"
  $LDFLAGS = "#{$LDFLAGS} -mmacosx-version-min=10.15"
end

have_library("c++") || have_library("stdc++")

if WITH_OPENSSL
  # mkmf links the .so from the collected .a files only, so cmake's
  # OpenSSL::SSL dependency is not carried over: name libssl/libcrypto here.
  if OPENSSL_PREFIX
    $CPPFLAGS = "#{$CPPFLAGS} -I#{File.join(OPENSSL_PREFIX, 'include')}"
    %w[lib lib64].each do |d|
      dir = File.join(OPENSSL_PREFIX, d)
      $LDFLAGS = "#{$LDFLAGS} -L#{dir} -Wl,-rpath,#{dir}" if Dir.exist?(dir)
    end
  elsif !pkg_config("openssl")
    (have_library("ssl") && have_library("crypto")) or
      fatal("could not link libssl/libcrypto (is libssl-dev installed?)")
  end
  $libs = "#{$libs} -lssl -lcrypto" unless $libs.include?("-lssl")
  $defs << "-DCHN_WITH_OPENSSL"
end

$objs = ["client.o"]
$srcs = ["client.cpp"]

create_makefile("clickhouse_native/clickhouse_native")
