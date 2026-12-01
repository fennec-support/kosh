# Koshka project rules

Koshka is a fast C and C++ shell. The interactive editor is vendored under
src/toiletline.

README.md is not modified without explicit approval. The Markdown manuals in
docs/ are the only source of the documentation. Invocation, options, moods,
syntax, runtime behavior, builtins, diagnostics, environment variables, startup,
and runtime files belong in docs/kosh_1.md. Startup file identity and format
belong in docs/kosh_5.md. New or renamed flags, moods, and builtins update
docs/kosh_1.md and completions/kosh.bash. Configuration changes update
docs/kosh_5.md. make docs renders each docs/NAME_SECTION.md into
man/NAME.SECTION through pandoc and scripts/md2man.lua, and the rendered pages
are committed with the Markdown change. Architecture and workflow changes
update this file.

## Writing

Write direct, grammatical sentences with explicit subjects and objects. Keep
technical terms, commands, conditions, exceptions, and uncertainty exact.
Remove process commentary, conversation references, change descriptions, filler,
forced humor, and duplicated claims. Use a modal or a stated condition when a
behavior depends on one. Keep present simple for behavior that holds every time.
Comments state facts about the current code and stay brief.

## Code

Use let for deduced locals and let const for immutable deduced locals. Functions
use fn name(...) throws -> ret. Pure virtual functions use abstract. Compare
pointers with nullptr.

Boolean names start with is_, should_, was_, did_, or has_. Counts end with
_count. Byte counts end with _byte_count. Measurement variables include their
units. Lambdas start with do_. Accessors start with get_ or set_.

Structs and classes with explicitly declared or inherited methods use PascalCase.
Types without methods use lower_snake_case. This rule also applies to nested
types. Constructors, destructors, operators, and static member functions count
as methods. Implicit compiler-generated special members do not. Free enums
retain lower_snake_case. File operations accept Path. Project-owned C and C++
files carry the license notice and a description of at most three sentences.
Vendored files do not receive the notice.

.clang-format defines the layout, and make fmt applies it. Lines hold at most
80 columns and indent by two spaces. fn stands on its own line above the
function name. An opening brace takes its own line after a function, class,
struct, union, or enum, and after a control condition that spans several lines.
Consecutive assignments, declarations, macros, and short case labels are
aligned. Wrapped parameters go one per line, and pointer and reference markers
attach to the name. A short if without an else may stay on one line, and a loop
body never does. clang-format adds no braces and collapses consecutive blank
lines into one. The body of an if whose condition contains && or || is braced
by hand. Blank lines between declarations, logical blocks, loops, and returns
are also added by hand.

Search for an existing owner, helper, parser, container, dependency, and every
caller before changing an interface. New abstractions, file splits, file merges,
and dependency upgrades require approval. Per-executor state passes through
EvalContext and constructors.

## Ownership

src/Main.cpp owns flags, startup, scripts, and the interactive loop.
scripts/baked/ owns the complete shell scripts built into Koshka.
scripts/generate-baked-scripts.sh takes one filename and emits its complete text
as a C++ string whose name is derived from that filename. The Make wildcard
collects that directory into the committed src/BakedScripts.hpp. Zig uses the
same Make target before compiling its consumers. make baked-scripts
regenerates it explicitly, and formatters exclude the generated header.
src/Lexer.cpp creates tokens. src/Parser.cpp creates the syntax tree.
src/Optimizer.cpp folds constants and dead branches.
src/EvalArithmetic.cpp builds and evaluates arithmetic trees. The lexer and
parser store a tree on each arithmetic expansion, arithmetic command, and
C-style for clause. Text that needs expansion is parsed after its expansion at
runtime.

A parser that collects errors recovers inside every command list. It records
the error, skips the failed statement by tokens with a stack of expected
closers, and continues the list. Conditions and bodies inside the skipped
statement still parse, so their errors are reported. A closer that an
enclosing list owns ends the inner list. Dialect errors go through
report_soft_error and do not stop the parse. The execution parser still stops
at the first error.

Evaluation is split across src/Eval.cpp and the Eval sources. Expression families
live in the Expressions sources. Shared helpers live in
src/ExpressionsInternal.hpp. Internal declarations use the owning namespace
followed by internal.

src/EvalRuntime.hpp owns runtime option values and command identities.
src/EvalStores.hpp owns evaluator store declarations and their supporting types.
src/Eval.hpp owns the evaluator interface and per-executor store composition.
EvalTypes.hpp, EvalSnapshot.hpp, and ExecContext.hpp include their runtime
prerequisites directly. A localized option save stores its option mask and
explicit-nounset flag in one optional record, including in scope snapshots.

src/Options.cpp owns the option registry. set, shopt, koshconf, the -o test,
SHELLOPTS, BASHOPTS, and $- read and write through it. Koshka settings without a
Bash letter belong to koshconf. Settings are written under their canonical
spelling, and legacy aliases resolve to the same registry entry. The kosh mood
fixes nounset, pipefail, failglob, and extended arithmetic on, and nullglob off.
Explicit option states survive changes between other moods.

src/Koshconf.cpp owns kosh.conf, its presets, and the KOSHCONF encoding. A write
resolves symlinks, preserves the target mode, writes beside the target, renames
the completed file over it, and locks the directory. Restricted shells reject
forms that change settings. Every spawn prepares the child environment and
rewrites an exported KOSHCONF.

EnabledCommandStore holds the builtin words and bundled utilities that enable
has turned on or off. Command lookup, completion, highlighting, hints, and
analysis read it through find_enabled_builtin, is_builtin_name_disabled, and
is_koshkit_utility_reachable on EvalContextState.

Each store owns its state and operations. Scope guards restore saved state.
Snapshots carry shell options, directories, the working directory, and the
creation mask. Fresh evaluators receive replayable source and framed store
sections, prepared environment state, and no startup files.

Owned source normalizes CRLF before lexing, analysis, evaluation, and diagnostics.
Substitution bodies use validation parsing where diagnostics need outer source
coordinates. Analysis reparses each body in its owning node and walks it in the
correct subshell scope.

The lexer stores a ParameterReference on each VariableReference segment in the
slot that other segment kinds use for their eval cache. The record holds the
form, name, subscript, and operator offsets, the routes that expand_word takes,
and the operand parsed into a Word whose substitutions use the segment caches.
Copies rebuild the record or share it in the same arena. Text that changes at
runtime, such as a nameref target or a brace expansion copy, is analyzed again
on each expansion.

Runtime diagnostics retain source frames, function calls, embedded sources, and
trap definitions. Source locations use 32-bit positions and interned source
indices. Syntax nodes store end positions separately. Diagnostics and LINENO
share a line index. Source owners invalidate cached line indexes before they
release or replace the indexed bytes. Temporary diagnostic copies and formatter
validation inputs follow the same rule.

Platform sources live in src/platform, and shared utility sources live in
src/util. src/platform/Platform.cpp selects POSIX or Windows code. Platform
calls and types stay behind src/platform/Platform.hpp and os wrappers. Routed
platform fragments compile through platform/Platform.o. Windows path
conversion and named-pipe behavior stay behind the platform wrappers.
Recursive chmod, chown, and chgrp walk through os::walk_tree, which addresses
each entry through its parent directory descriptor. Directory traversal that
outlives one call uses os::DirectoryCursor, which owns its handle and exposes
one DirectoryChild per next() call.
Platform.hpp owns platform, architecture, and compiler detection. Platform
branches use K_PLATFORM_IS or K_PLATFORM_ISNT with bits such as K_POSIX and
K_WIN32. Architecture branches use K_ARCH_IS or K_ARCH_ISNT with K_X86_64,
K_ARM64, K_X86, or K_ARM. Compiler branches use K_COMPILER_IS or
K_COMPILER_ISNT with K_CLANG, K_GCC, K_MSVC, or K_COSMOCC. Internal guards and
support vectors use the K_ prefix. Android includes the Linux and POSIX bits,
and each BSD target includes the BSD and POSIX bits. An unknown architecture
has an empty support vector. Compiler bits track the frontend, MSVC ABI, and
Cosmo driver independently. GNU extension branches accept GCC, Clang, or
Cosmo. Common.hpp includes Platform.hpp with K_PLATFORM_DETECTION_ONLY to
load detection without operating-system headers. A later full inclusion loads
the platform API. Libc and API availability checks remain separate.

src/Completion.cpp owns completion scanning and the completion sources.
Completion, highlighting, diagnostics, and koshkit cat share the tolerant
scanner and semantic roles. Readers of shell source use the shared heredoc
delimiter and terminating-line helpers.

The interactive loop warms the working-directory index before each prompt.
Prompt validation starts a directory epoch. Completion and highlighting reuse
that epoch and defer uncached documentation loads without blocking the editor.
The language server follows relative sources from the document directory.
Rename edits use semantic spans and preserve variable sigils and braces.
Rename reads builtin operands, arithmetic text, and associative arrays from the
analysis symbol records. A document with a syntax error still runs analysis for
those records and reports only the syntax error.

src/CLILive owns live views, the screensaver, retained rows, terminal state,
one synchronized frame write, and the pager behind koshkit more and less.
Redirected frames contain no escape sequences. The pager takes keys from the
controlling terminal through os::open_terminal_input and copies its input when
standard output is not a terminal.

## Startup

kosh_main builds CommandLine, invocation_identity, InheritedShell, startup
configuration, input_plan, and session_config in that order. It seeds session
variables, applies startup configuration, then runs startup and finishes startup.

The startup configuration loads the system file, the user kosh.conf, and inherited
KOSHCONF, then removes KOSHCONF from the environment. It settles a configured
mood before the input plan and applies configured init_moods for an interactive
or login shell after it. A release build has no system-file override. Restricted
or privileged invocations ignore KOSHCONF. A login or interactive kosh mood
sources the trusted rc.kosh beside the system kosh.conf, then scripts/rc.kosh
from the user configuration directory. The . builtin runs a Bash startup file
or a file with another shebang in that mood and restores the kosh mood
afterwards.

A koshkit utility runs through run_as_multicall before shell startup. The chunk
loop uses ScriptCursor, InteractiveSession, and LintRun. For an interactive
shell over a script operand or a stdin that is not a terminal, ScriptCursor
takes one complete command at a time, and count_complete_commands decides when
a command is complete. run_script_contents parses, analyzes, and evaluates one
script run plan.

## Completion and editor

Command completion uses keywords, builtins, bundled utilities, functions, aliases,
and PATH. KEYWORD_ENTRIES is the sole keyword catalog. Aliases expand up to
eight levels before builtin and koshkit flag lookup.

The completion menu narrows command, path, and koshconf option lists by exact,
smart-case, and subsequence tiers. Other lists retain their candidates. A
callback runs again after a word boundary, a quote, an equals sign, an at sign,
a slash, an erase below the gathered token, or a changed match tier. Deferred
gathers use the pending protocol and the 24 millisecond menu debounce. TAB,
navigation keys, and row acceptance gather immediately. An argument with an at
sign is highlighted as a URL when the command takes ssh or teleport targets.

The completion_origin type separates a fresh Tab, a menu reload, and ghost or
other callers. A listing from a fresh Tab or menu reload matches the whole
token; other callers match to the caret.

The native path menu opens directories with Right, goes to the parent with
Ctrl-Left, and previews details or up to 15 directory entries in a right pane.
A preview follows a symlink for display, reports a dangling or unavailable
target, and identifies special files without opening them. The fuzzy search
walks breadth-first with one resumable os::DirectoryCursor and does not follow
directory symlinks. The file picker seeds its query from the shell token,
recolors the unresolved query, and inserts the picked path instead of opening
it when the host has no open callback.
The picker indexes matches by tier during traversal. It keeps entry IDs stable
while stronger matches move ahead of weaker ones and while it sorts ties.

Inline hints use builtin and koshkit registrations, aliases, functions, manpage
caches, and help caches. They do not search PATH or open files. The editor owns
hint layout and keeps rows within the terminal space available below the input.

The full-screen layout redraws only the rows that differ from its previous
frame and scrolls moved rows with a scroll region. The stored rows hold while
the terminal size is the same and nothing else flushed since that frame.

Raw mode handles kitty disambiguation, xterm modifyOtherKeys, signal keys,
terminal restoration, and legacy key conversion. The interactive loop enters
raw mode only after job reports, PROMPT_COMMAND, prompt expansion, and the
prompt itself have run.

Kosh maps Toiletline assertions and allocation failures to GUARANTEE in every
build mode. The editor registers its emergency exit hook before initialization
can enter raw mode, including when Calc or Slurp starts the editor.

## Data and process behavior

A forked child marks inherited jobs so wait cannot reach them. An asynchronous
pipeline owns and reaps every stage. POSIX stages share a process group. A
background child, coprocess, or asynchronous stage does not own the terminal.
A foreground pipeline or subshell under job control has its own process group,
and a stop registers its remaining processes as one job.
As process 1, the shell records each child it forks or spawns in the platform
layer, reaps only unrecorded zombies after SIGCHLD at statement and input
boundaries and while it waits for a child, sends SIGTERM and then SIGCONT to
every other process, and waits for every child before it exits after SIGTERM.

Every descriptor the shell creates is close-on-exec. A descriptor installed at
its target number goes through install_descriptor, which clears the flag even
when the open already returned the target. A pipe puts its writer and reader
in different processes when either side can exceed the pipe buffer. Forked stages close descriptors owned by the parent
before taking input. Parent processes close unused pipe endpoints after
CreateProcess.

Windows process substitution uses a private pipe and a relay thread for the
public FIFO. The relay serves one reader at a time, retries busy opens, repeats
bytes not reported as consumed, and closes every listening instance before
cleanup completes. Internal named pipes use random names, reject remote clients,
create their first instance exclusively, and allow only the current user and
SYSTEM.

## Build and tests

Use root make targets. make MODE=rel builds ./kosh. make MODE=dbg builds the
sanitized debug binary. make MODE=cov builds coverage. make MODE=tinyrel builds
the size-focused binary. make test runs Kosh, CLI, completion, highlighting,
POSIX, and Bash suites. make toiletline_test runs the editor suite. make
completions rebuilds the generated koshkit block of completions/kosh.bash from
koshkit --list-flags after a koshkit flag changes.

Zig delegates compilation to src/Makefile and installs its resulting binary.
Its mode, no-toiletline, no-koshkit, pgo, and pgo-profile options map
to the corresponding Make variables. Make owns source selection, compiler
flags, platform libraries, and generated baked scripts. Linux and macOS CI
share scripts/verify-test-toolchain.sh. CI regenerates manual pages, baked
scripts, and utility completions and rejects differences from committed files.
The Zig adapter rejects architecture selections the Make toolchains cannot
honor. An explicit Windows ABI must match the selected compiler target.
NO_TOILETLINE=1 make test runs the noninteractive history contract through
the ordinary failure aggregator; editor-only PTY cases are excluded.

NO_TOILETLINE=1 make and NO_KOSHKIT=1 make use separate object directories.
GUARANTEE(condition) and GUARANTEE(condition, "literal reason") evaluate the
condition once. A failed guarantee attempts to write a source-located fatal
diagnostic, then traps in debug or exits the current process with status 1 in
release. The literal reason replaces the condition text when it is nonempty.
The diagnostic ends with "Exiting after a catastrophic failure." and colors
only "fatal" in bold bright red when stdin and stderr are terminals, NO_COLOR
is empty or unset, TERM is not dumb, and a Windows console already has virtual
terminal output enabled. Failure handling does not allocate, unwind C++
objects, or run shell EXIT traps. The owning interactive process restores its
terminal before the diagnostic attempt. The diagnostic uses one best-effort
write of at most 4096 bytes, and a blocking stderr can delay exit.
Container and allocator precondition guarantees are always enabled in every
build mode.
make pgo-profile runs scripts/pgo.sh, which trains an instrumented release build,
trains a context-sensitive instrumented build that uses the first profile, and
merges both into pgo/kosh.profdata. make pgo also builds ./kosh with that
profile. On macOS both targets require the Homebrew llvm and lld formulae.
The release workflow trains the profile natively in the builder image and
builds the Linux and macOS binaries with it. zig reads the profile after the
llvm-profdata that matches its LLVM version rewrites it. The Windows build
uses GCC and no profile. Code the training does not reach, such as the
interactive editor, is compiled as cold code there. make
bench also lints and formats a script from test/bench/generate-script.sh, and
the length of that script follows SCALE.
make fuzz builds the libFuzzer harnesses in test/fuzz with MODE=fuzz and runs
each for FUZZ_SECONDS. A harness passes its input to one parser, and the shell
objects carry no main in that mode.
Rebuild the ordinary configuration before the next test run. Completion tests
require debug. Bound interactive and long-running commands.

Focused tests use direct Make targets with matching MODE, BIN, and TARGET. The
owning runner controls setup, comparison, cleanup, and result paths. Refill
records output but does not validate behavior. Validate every changed golden
against output, status, diagnostics, side effects, and platform branches.
A failed direct test returns a nonzero status and prints its diagnostics.

Kosh has no native unit tests. Behavior is covered by shell and utility cases.
Test runners use the host shell. The shell under test is passed through BIN.
Keep test owners that share result paths sequential.

## Workflow

Read this file and applicable scoped guidance before planning, reviewing, editing,
writing tests, or committing. Preserve unrelated working-tree changes.

Resolve optional files with rg --files. Verify unfamiliar commands, paths,
interpreters, targets, and environment variables in their execution context.
Run independent reads separately. Keep redirected logs tied to the runner's
working directory.

Use apply_patch for edits. Inspect the exact target immediately before a broad
patch. Print the before-and-after table after each edit batch. Inspect the full
diff, git diff --check, untracked files, and changed goldens before committing.
Verify the active git identity, stage only intended paths, inspect staged
name-status, and keep commit body lines within 72 columns. Never push or create
external artifacts.

## Failure prevention

Recorded mistakes are in [MISTAKES.md](MISTAKES.md). Review the matching entry
before repeating a similar action.

Resolve file paths and executables before invoking them. Read scoped guidance
before changing tests. Search callers and failure contracts before changing a
shared interface. Wait for a build to finish before testing its binary. Use rmdir
for empty directories. Resolve log parents before redirecting output.

Use the owning Make target or export its required runner variables. Keep the host
shell for runners and BIN for the shell under test. Run Windows test targets in
separate steps. Inspect utility flag lists before replacing host commands.
Inspect non-command variable uses before bulk replacement.

Use full paths when assertions require them. Capture one untimed output for
comparisons and discard repeated timing output. Resolve timing tools and serialize
measured workloads. Verify input files before measuring. Bound large reads by
bytes and lines.

Use a throwaway clone or archive for read-only review agents. Do not detach or
change the main checkout from a review agent. Give parallel worktrees private
scratch directories. Check disk space before parallel builds and remove merged
worktrees.

Run PTY tests through their shell wrappers. Judge direct test targets by
their final status line. Keep process cleanup tied to an exit marker. Preserve
platform-specific file attribute semantics when simplifying filesystem code.

A failed review tool call must be checked against the available tool scope before
another parallel call is composed.

The host ps command can report macOS session identifiers directly. Do not scan
each process separately. A shell filter must read its input to the end when the
producer can report EPIPE. Use a fresh tmux socket after stopping a server and
poll for text the pane is known to show.

Create symlinks one at a time when the destination directory does not yet
exist. A full path assertion needs long directory output. A link attribute check
must preserve Windows behavior and must not be replaced blindly with a stat that
follows links.

Cross builds use make -C src TARGET=Windows_NT MODE=rel. Wine probes use the
host shell and WINEDEBUG=-all. A Windows runner receives its test binary through
BIN, not as the runner interpreter. PowerShell environment assignments use its
own syntax.

Read test wrappers before invoking Make. A .py PTY probe runs through its
.sh wrapper. Judge direct test status from the final status line. An
editor test waits for an exit marker instead of a fixed sleep.
