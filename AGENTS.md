# AGENTS.md

MFOutput is an AviUtl2 output plugin (`.auo2`) built on Media Foundation.
It is C++ with named modules and `import std;`, built with MSVC in
Visual Studio. Source files use CRLF line endings.

## Layout

- `mfoutput/` - the plugin: `core`, `configure`, `frame_conversion`,
  `media_types`, `mp4_fast_start` modules, plus `dllmain.cpp` with the
  plugin entry points.
- `tests/` - CppUnitTest tests for fast-start and frame conversion.
- `MFOutput.Common.props` - compile/link settings shared by both
  projects; reference it as `$(SolutionDir)MFOutput.Common.props`.
- `third_party/` - submodules: WIL, GSL, and the AviUtl2 SDK mirror.
  Include headers by feature (for example `<wil/result_macros.h>`,
  `<gsl/narrow>`), not umbrella headers such as `<gsl/gsl>`.

Build `MFOutput.slnx` in Visual Studio (x64). The main project runs
Microsoft Code Analysis (`AllRules.ruleset`) on build; keep it at zero
warnings. Formatting is decided by `.clang-format` (LLVM-based); run
clang-format instead of matching style by hand. `.clang-tidy` is present
but clang-tidy is not enabled:
build-time clang-tidy cannot read MSVC module interfaces (`.ifc`)
for `import std;`, so do not wire it into the build.

## Conventions

- Boundary types match the API side (`BYTE*`, `LONG`, `INT_PTR`,
  `UINT`, `WPARAM`, `LPARAM`, `BOOL`, `LPVOID`, `LPCSTR`, `DWORD`,
  `WCHAR`); inside, use types with a width or meaning guarantee
  (`std::byte` for opaque frame/audio bytes, `unsigned char` for
  bytes read as numbers, `std::int32_t`, `bool`, scoped enums
  instead of `bool` parameters). Variable names carry meaning, not
  prefixes.
- Write `std::` explicitly; list own-module names with `using`
  declarations. Do not use `using namespace std;`.
- Non-null NUL-terminated strings are received as
  `wil::nonnull_zwstring_view`; project-file keys are UTF-8 and use
  the `nonnull_zu8string_view` alias, converted to `LPCSTR` in one
  `gsl::suppress` function. Do not change the key strings.
- Failures inside are exceptions; only the plugin-table callbacks in
  `dllmain.cpp` convert to `bool`, and they log the caught exception
  first. Host-contract `bool` stays as is. Silent no-ops are bugs:
  throw instead. Dialog failure is distinct from Cancel.
- Validate inputs at entry (path, host callbacks, even positive
  dimensions, frame rate, channels, sample rate, counts) and throw
  `std::invalid_argument` when out of range. An unknown extension is
  treated as `.mp4`.
- Use named constants (`ERROR_SUCCESS`), not bare `0`. Alternative
  operators (`not`, `and`, `or`, `bitand`) are the house style.
- Ownership is WIL `com_ptr` plus the sample ring; a returned
  `WriteSample` does not mean the encoder finished reading, so reuse
  is gated on `GetStatistics`. Shared configuration is guarded by a
  `wil::srwlock` always taken exclusively, which keeps
  `snapshot_config` `noexcept`; callers work on a copy.
- Output goes to a staging file first, is flushed, then swapped in
  with `MoveFileExW`. Temporary files use GUID names with exclusive
  creation and scope-guard cleanup; never overwrite or delete
  existing files. Do not use `MFCreateTempFile`.
- Fast-start validates box structure before touching the original
  and refuses to overwrite existing `.faststart.tmp`/`.bak` files.
  Test helpers intentionally use a different implementation than the
  code under test.
- State assumptions at declarations: throwing, COM/MFStartup
  prerequisites, argument agreement, supported extensions, saved
  keys, defaults, and clamp ranges. Color space is assumed automatic
  with limited range because the SDK cannot report it; there is no
  hardware-path fallback.
- Prefer fixing analysis warnings by type and shape over suppression;
  suppress only with a stated reason.

## Before proposing candidates or settings

Check current use sites, project files, defaults and implicit
enablement, dedicated tags and their exact names, past verification
results and reasons for rejection, required installed components,
and intermediate-format compatibility.
