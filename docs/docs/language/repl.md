# REPL Reference

Commands, profiling, keyboard shortcuts, and script mode for the Rayfall REPL.

## Starting the REPL

The `rayforce` binary picks its mode from the arguments and from whether stdin and stdout are terminals:

```bash
# Interactive mode — full line editing, highlighting, completion
./rayforce

# Run a script file
./rayforce script.rfl

# Run a script from stdin, a pipe or a FIFO
generate_script | ./rayforce -

# Pipe mode — a line REPL on stdin, no colour output
echo '(+ 1 2)' | ./rayforce

# Server-only mode — -p, no script, no -i, stdin and stdout not terminals
./rayforce -p 5000 < /dev/null > rayforce.log 2>&1
```

Two separate checks decide what runs. First, the arguments decide whether a script runs and whether a REPL follows it:

| Invocation | What runs |
|---|---|
| A script (`FILE`, `-f FILE`, `-f -`), no `-i`, no `-p` | [Script mode](#script-mode): the script runs as one program, only its last value is printed, then the process exits (1 if the script failed). Stdin is not read beyond the script: `-f -` reads the script from it, and with `-f FILE` any other piped input is ignored. |
| A script with `-i` | The script, then the REPL (even when the script failed; the process then exits 1 when the REPL ends). |
| A script with `-p`, no `-i` | The script, then the REPL if the script succeeded; a failing script closes the listener and exits non-zero. |
| No script, `-p`, no `-i`, stdin **and** stdout not terminals | Server-only mode: prints `no terminal — running in server-only mode` on stderr and runs the IPC poll loop; stdin is never read. See [IPC Server Mode](../storage/ipc.md#server-mode). |
| No script, any other case | The REPL. |

Second, once the REPL starts, stdin alone picks which REPL it is; stdout is not looked at:

| stdin | REPL | At EOF |
|---|---|---|
| A terminal | Interactive, with the line editor. | Ctrl-D exits, even with `-p`: the listener closes with the process. |
| Not a terminal | [Pipe mode](#pipe-mode): a line REPL that prints one result per balanced submission. | Exits, unless a listener or connection is open (with `-p` it keeps serving until stopped) or timers are pending (it waits until they are spent). |

Either REPL exits with code 0, or 1 when it follows a failed script (`-i`). Stdout matters only to the server-only check. Non-terminal stdio alone does not select server-only mode: without `-p` there is no listener and piped stdin goes to the pipe-mode REPL (when no script runs, or after one with `-i`), and with `-p` piped stdin is evaluated too when stdout is a terminal, or `-i` is given, or a script ran and succeeded.

Interactive mode is detected automatically when stdin is a terminal. On startup the REPL prints a banner with the version, CPU, memory, logical CPU count, and worker count, ending with a line that points to `:?` (the command list) and `:h NAME` (how a builtin is called; see [REPL Commands](#repl-commands)), then shows the `‣` prompt. By default the pool has one thread per logical CPU the process may use (see [Pool Size](#pool-size)). Use `-c N` to choose a total worker count explicitly: N must contain decimal digits only; `0` selects the automatic size, and `1..1023` sets the total count, including the main thread. Values outside this range are rejected before the pool starts. Individual operations may use fewer tasks when their workload or memory budget requires it. Use `-m SIZE` (`--mem`; a byte count or a `K`/`M`/`G`/`T` suffix) to set the RAM budget: anonymous memory past it spills to disk instead of risking the OOM killer. `(.sys.mem)` reports the effective value as [`anon-watermark`](../namespaces/sys.md#sys-mem). Use `--query-mem SIZE` (same size syntax) to bound one request: a REPL line or an IPC message whose heap allocations, less what it freed, grow past SIZE is stopped at its next cancel checkpoint and answers a `limit` error. A `limit` error is not a rollback: what the request had already bound stays bound, and a request that crossed SIZE without reaching a checkpoint runs to its end, keeps its writes and still answers `limit`, so retry it only from a known state. A request written to the journal (a sync request with `-l`/`-L` or [`.log.open`](../namespaces/log.md), an async one with the [posts switch](../namespaces/log.md#log-posts) on) is not limited: replay runs it to its end, and a limit live would leave the server in a state recovery does not rebuild. The startup script is not limited. No limit by default. Use `--query-time MS` to bound how long one request may evaluate, in milliseconds: a REPL line or an IPC message still running MS after it started evaluating (time queued behind other requests is not counted) is stopped at its next cancel checkpoint and answers a `limit` error naming the time it ran and the limit. A sync `.ipc.send` it is waiting in forwards a cancel to its server. As with `--query-mem`, it is not a rollback, journaled requests and the startup script are not limited, and there is no limit by default. Embedders set it with [`ray_query_time_set_limit`](../c-api/core.md#ray_query_time_set_limit-ray_query_time_limit).

Under a cgroup CPU quota (`docker --cpus`, systemd `CPUQuota=`) the default pool has one thread per CPU of the quota, rounded up. A `-c` larger than the allowed CPUs prints a warning. See [Running Several Instances](../guides/instances.md) for choosing CPUs per instance.

### Plain Terminals

On Linux and macOS, when `TERM` is `dumb`, empty or unset, the interactive REPL prints no colours, cursor movement or progress bar, so its output is readable without a terminal emulator (CI logs, tools that allocate a pty, screen readers). It is still interactive: the banner, the `‣` prompt, `:` commands, multi-line input and comments work as usual. The terminal itself echoes and edits the line, so highlighting, completion and history keys are not available; Ctrl-C drops the line and Ctrl-D on an empty line exits. One submission holds at most 4094 bytes, and the terminal may allow less per line (1024 bytes on macOS). Set `TERM` to your terminal's name, such as `xterm-256color`, to get the line editor.

### Pool Size

With no `-c`, or `-c 0`, and no `RAYFORCE_CORES` in the environment, the pool has one thread for every logical CPU the process may use, the main thread included. On Linux that is the CPUs of its affinity mask (every online CPU unless `taskset`, a cpuset or `docker --cpuset-cpus` narrowed it), and no more than its cgroup CPU quota, rounded up; elsewhere it is every online CPU. Both hardware threads of an SMT core count. A non-empty `RAYFORCE_CORES` (see [Environment Variables](#environment-variables)) replaces this size, with or without `-c 0`; only a positive `-c N` overrides it. The default suits large scans, grouping, sorts and joins, which keep every thread busy. It costs CPU time in two cases:

- **SMT machines.** The second thread of a core shares that core's load and store units, so it adds little wall time and a lot of CPU time. On a 4-core, 8-thread desktop a join probe took 0.70 s at the default and 0.67 s at `-c 4`, for twice the CPU time (5.17 s against 2.59 s). On an 8-core, 16-thread laptop it took 0.16 s at both `-c 8` and the default, which spent 1.7 times the cycles ([#599](https://github.com/RayforceDB/rayforce/issues/599)). Large analytic queries can still gain from the extra threads: over a 43-query benchmark on that desktop the per-query times were 2.7% shorter at the default than at `-c 4`.
- **Small or mostly single-threaded services.** A service whose work fits one thread gains nothing from the extra threads, and they still cost CPU time when its queries reach the pool. On an 8-core, 16-thread laptop one such service used 8% of a core at the default and 6% at `-c 1` or `-c 2`, for the same rows ([#1491](https://github.com/RayforceDB/rayforce/issues/1491)).

Without SMT the default costs little: on a 14-core laptop (10 performance and 4 efficiency cores) the default was never slower than `-c 10` beyond noise and was 5 to 9% faster on joins, partitioned scans and grouping 50M rows by 5M keys, for 14 to 31% more CPU time per query ([#1491](https://github.com/RayforceDB/rayforce/issues/1491)).

Set `-c N` for a service that is not bound by scans: the number of physical cores (`lscpu`: `Core(s) per socket` × `Socket(s)`) on an SMT machine, or 1 or 2 for a service that is mostly single-threaded and does not need its queries to finish sooner. `(.sys.info)` reports the pool as `workers`, the main thread included, and the CPUs the process may run on as `cores` (under a CPU quota `cores` still counts every allowed CPU):

```bash
rayforce -c 8 -p 5001
```

```lisp
(get (.sys.info) 'workers)   ; 8
```

To keep a large job fast while small joins stay on one thread, raise [`.sys.join.par.min`](../namespaces/sys.md#sys-join-par-min) instead of lowering `-c` (see [Parallel probe floor](../queries/joins.md#parallel-probe-floor)).

### Environment Variables

The thread pool reads these once, when it is created (process start, or the first parallel operation):

| Variable | Default | Description |
|---|---|---|
| `RAYFORCE_CORES` | unset | Number of background worker threads when no `-c` is given (the main thread is one more). Unset or empty keeps the [default size](#pool-size); `0`, or a value that does not start with a positive number, gives the main thread alone. It also applies under `-c 0`. The test harness sets it to keep spawned processes small. Only a positive `-c N` overrides it. |
| `RAY_POOL_STEAL` | `1` | How workers claim tasks. `1`: each worker owns a contiguous slice of the table and steals halves of other workers' remaining slices once its own is done — sequential access and a stable row-to-worker mapping. `0`: every worker claims the next task from one shared cursor. Results are identical; set `0` only to A/B the two schedulers. |
| `RAY_POOL_TRACE` | unset | `1` prints a per-worker histogram to stderr when the pool is destroyed (at exit): tasks each worker ran from its own slice versus stolen ones, and the number of steals. Use it to see how evenly work splits across workers on a given machine. |

[`load`](functions.md) and [`require`](functions.md) read these at every call, when a relative path is not found in the working directory:

| Variable | Default | Description |
|---|---|---|
| `RAYFORCE_HOME` | unset | One directory, taken literally (a `:` in it is part of its name), searched after the working directory. |
| `RAYFORCE_PATH` | unset | Directories searched in order after `RAYFORCE_HOME`, separated by `:` (`;` on Windows). Empty entries are skipped and a trailing slash is accepted. The first file that exists is evaluated and is what `(.sys.args)` reports as `source`; a failure other than a missing file (a directory, no permission, an entry that is not a directory) stops the search and names that path. When the file is found nowhere, the `io` error names the paths tried, in order, as many as its 255 bytes hold whole, and counts the rest (`and 2 more`). The count is always whole: a `load` argument too long to leave room for it is cut, at a character boundary, and ends in `...` inside its quotes. Likewise the reason a path could not be opened or read (`Not a directory`, `File name too long`, `is a directory`) is always whole: a path too long to leave room for it is cut the same way. Absolute paths never consult either variable. |

### Shared libraries { #shared-libraries }

Rayforce has no built-in library directory: a relative path is looked for in the working directory, `RAYFORCE_HOME` and `RAYFORCE_PATH`, and nowhere else. By convention, a package of Rayfall libraries installs its `.rfl` files into `<prefix>/lib/rayfall` (`/usr/lib/rayfall` for a distribution package, `/usr/local/lib/rayfall` for a local install), one subdirectory per package if it likes, and a service that uses them adds that directory to `RAYFORCE_PATH`:

```sh
export RAYFORCE_PATH=/usr/local/lib/rayfall:$HOME/rayfall
```

A file of the same name in the working directory or in `RAYFORCE_HOME` is found first, so give library files distinctive names (or a package subdirectory, `(require "mypkg/conn.rfl")`).

Load a library with [`require`](functions.md) rather than `load`: `require` evaluates a file once per process, however many scripts ask for it and by whatever name (relative, absolute or through a symlink: one real path is one file), and answers every later call with the value the first evaluation gave, so a library that holds state (a connection, a cache) is set up once. A `require` that fails (a missing file, a parse error, a `raise`) is not kept, and the next one evaluates the file again; a library that requires itself while it is being evaluated, directly or through another file, is a `domain` error `require: circular` naming its real path. `load` evaluates the file at every call.

```lisp
(require "conn.rfl")   ; evaluates conn.rfl, answers its last value
(require "conn.rfl")   ; the same value, conn.rfl is not evaluated again
```

A library file can declare its public interface with top-level [`export`](functions.md) forms — with no outer wrapper or extra indentation. Top-level `let` bindings stay private to the file, unshadowed builtins referenced by the file resolve to their registered definitions (even if the caller rebound them), and the file returns a dictionary containing only the exported names:

```lisp
;; math.rfl
(export [sinh cosh] {tanh: my-tanh})

(let half-exp (fn [a] (let h (exp (* 0.5 a))) (* (* 0.5 h) h)))
(let sinh (fn [x] (let h (half-exp (abs x))) (let m (- h (/ 0.25 h))) (if (< x 0.0) (neg m) m)))
(let cosh (fn [x] (let h (half-exp (abs x))) (+ h (/ 0.25 h))))
(let my-tanh (fn [x] (/ (sinh x) (cosh x))))
```

Multiple `(export ...)` forms may appear at top level, and each accepts symbol vectors `[a b]` and alias dicts `{public: local}`. Calling `export` outside the top level of a loaded file raises `domain`. A file with no top-level `export` evaluates as an ordinary script and returns its last expression.

## REPL Commands

All commands start with `:` and are handled before expression evaluation.

The piped REPL still limits expressions to 4,095 bytes, including newlines between lines, and discards a longer one through its closing line. Use `./rayforce -` for longer scripts. An expression containing a raw NUL is now rejected the same way; earlier versions could evaluate the text before the NUL. Write `\000` for a NUL in a string.

Piped colon commands now run only as complete lines of at most 4,095 bytes, excluding LF or CRLF. Remove excess padding even on existing commands such as `:h avg`. A raw NUL or an overlong line rejects the entire command. CRLF now works like LF for commands, so `:q` on a CRLF line exits the REPL.

| Command | Alias | Description |
|---|---|---|
| `:?` | `:help` | Display the command list. |
| `:h NAME` | `:help NAME` | Show how a builtin or lambda is called (see [below](#help-for-a-name)). |
| `:search TEXT` |  | Find public builtins by name, summary or usage. Try `:search moving average` or `:search "correlation"`. Use 1–128 bytes of nonblank text without NUL. Empty, oversized or malformed queries print usage once. In piped input the REPL discards the entire rejected line and resumes on the next line. Shows up to 20 ranked `name — summary` lines. See [`.repl.search`](../namespaces/repl.md#repl-search) for scripts and ranking. |
| `:t` | `:timeit` | Toggle profiling on/off. |
| `:env` |  | List all defined variables with their types. |
| `:clear` |  | Clear the screen. |
| `:q` | `:quit` | Exit the REPL. |
| `:ns` |  | List all namespaces with descriptions. `:ns .sys` lists members with FQN, args, and summaries. |
| `:example NAME` |  | Show practical usage examples for a builtin. |
| `:syntax [TOPIC]` |  | Syntax reference: `set`, `fn`, `if`, `do`, `types`, `table`, `select`, `update`, `query`, `semantics`. |
| `:howto [TOPIC]` |  | Task-oriented recipes: `join`, `csv`, `filter`, `aggregate`, `dml`, `persist`, `function`, `files`, `temporal`. |
| `:tutorial` |  | Interactive guided tour for beginners. |
| `:related NAME` |  | Show related functions to explore next. |

You can also exit with `\\`, `exit`, or **Ctrl-D** on an empty line.

## Help for a name { #help-for-a-name }

`:h NAME` (or `:help NAME`) prints what [`.repl.signature`](../namespaces/repl.md#repl-signature) reports for `NAME`, formatted for reading. It resolves the name by the same rules: a global, or a dotted path through dictionary members. Nothing is evaluated or called.

- **A builtin:** its documented call forms, one per line, from the engine's usage table (the text its errors cite), then its one-line summary. Through an alias, the header names the builtin the alias holds.
- **A lambda:** its call shape from its parameter names.
- **Flags:** `special form`, `restricted under -U`, and `restricted under -U on a named target` are added where they apply. The last is `update`, `delete`, `insert` and `upsert`, which run on a table value and are refused only on a named target. Then how it treats a collection, from `.repl.signature`'s `atomic`, `elementwise` and `aggregate`: `atomic`; or `element-wise`, or `element-wise in argument 1` when only some arguments map; and `aggregate`. `element-wise` is the row-shape record queries plan by, so for `if` it describes a query: an ordinary `if` with a boolean-vector condition needs an else arm (see [`.repl.signature`](../namespaces/repl.md#repl-signature)).
- **Anything else:** one line: a namespace root (`:h .sys`) gives its number of names and how to ask for one, `true` and `false` are literals, and a value or a missing name says so.

```
‣ :h min
min: builtin (unary), aggregate
  (min <x: vector, atom or list>)
  (min <a: num> <b: num>)
  Reduce one vector, or choose the element-wise minimum of two values, in their promoted type (null lowest); f32 input answers f32
‣ (set add (fn [a b] (+ a b)))
‣ :h add
add: lambda
  (add a b)
‣ :h if
if: builtin (vary), special form, element-wise
  (if <cond: bool or bool vector> <then> [<cond> <then> ...] [<else>])
  Conditional: (if c1 r1 c2 r2 ... else?) — first truthy condition wins
‣ :h .ipc.close
.ipc.close: builtin (unary), restricted under -U
  (.ipc.close <handle: i32 or i64>)
  Close an IPC connection handle
‣ :h nosuch
nosuch: not defined
```

Bare `:?`, `:help` and `:h` list the commands. Scripts and editors ask `.repl.signature` itself, which returns the same facts as a dict.

## Hints for undefined names { #name-hints }

At the prompt, the error for an undefined name is followed by the builtin you may have meant:

```
‣ mean
error: name: 'mean' undefined
hint: did you mean 'avg'?
‣ join
error: name: 'join' undefined
hint: did you mean one of these?
  left-join: Left join — all left rows, unmatched filled with null
  inner-join: Inner join — only matching rows from both sides
```

- **Names from other tools:** `cor` (`pearson_corr`), `mean` (`avg`), `shift` (`lag`), `keys` (`key`), `join` (`left-join` or `inner-join`) and `index` (`at` or `find`). Where two are listed, they do different things.
- **Typos:** a name of 3 to 32 bytes that is one typo away from exactly one builtin: a character added, dropped or replaced, or two neighbours swapped. When several builtins are that close, there is no hint.

Only builtins are suggested, never your own names, nor a builtin whose name you have bound to something else. The hint is printed only when the REPL reads from and prints to a terminal: scripts, pipes, remote sessions and errors sent back by a server have none, and the error that `try` hands to its handler is unchanged.

## Profiling with :t

Toggle profiling with `:t`. When active, every evaluation emits a nested span tree showing where time was spent:

```
‣ :t
. Timeit is on.
‣ (+ 1 2)
3
╭ top-level
│ ✶  parse: 0.016 ms
│ ✶  eval: 0.004 ms
╰─┤ 0.025 ms
‣ :t
. Timeit is off.
```

Spans nest automatically. The DAG executor reports sub-spans for optimizer passes (type inference, fusion, predicate pushdown) and per-morsel execution when applicable. A progress bar appears for long-running operations.

For one-off measurement, use the `timeit` builtin which returns elapsed time in milliseconds:

```lisp
(timeit (+ 1 2))
;; => 0.003
```

## Multi-Line Input

The REPL auto-detects incomplete expressions by tracking unmatched brackets `( [ {`. When the current input has unmatched openers, pressing Enter starts a continuation line instead of evaluating:

```text
‣ (set double
    (fn [x]
      (* x 2)))
; evaluated after the closing ) balances all openers
```

The parser is aware of string literals and `;` comments, so brackets inside strings or comments do not affect the count.

At the interactive prompt and in piped input, a line holding only whitespace or a `;` comment is skipped like an empty line, so examples can be pasted with their comments. A comment inside an unfinished expression stays part of it.

## Keyboard Shortcuts

| Key | Action |
|---|---|
| **Up** / **Ctrl-P** | Previous history entry |
| **Down** / **Ctrl-N** | Next history entry |
| **Left** / **Ctrl-B** | Move cursor left |
| **Right** / **Ctrl-F** | Move cursor right (at end of line accepts ghost text) |
| **Alt-B** / **Ctrl-Left** / **Alt-Left** | Move one word left |
| **Alt-F** / **Ctrl-Right** / **Alt-Right** | Move one word right |
| **Home** / **Ctrl-A** | Move to start of line |
| **End** / **Ctrl-E** | Move to end of line |
| **Tab** | Autocomplete (cycles through candidates) |
| **Ctrl-R** | Reverse incremental history search |
| **Ctrl-K** | Kill from cursor to end of line |
| **Ctrl-L** | Clear and redraw the screen |
| **Ctrl-T** | Transpose characters around the cursor |
| **Ctrl-U** | Kill entire line |
| **Ctrl-W** | Delete word backward |
| **Alt-D** | Delete word forward |
| **Alt-Backspace** | Delete word backward |
| **Delete** | Delete character at cursor |
| **Backspace** | Delete character before cursor |
| **Ctrl-C** | Cancel current input (interrupts running evaluation) |
| **Ctrl-D** | Exit on empty line, otherwise delete character at cursor |
| **Esc** | Cancel tab-completion cycling |

## Syntax Highlighting

The REPL highlights input in real time as you type:

- **Keywords** and special forms (`set`, `fn`, `select`, `if`, ...)
- **Strings** in double quotes
- **Standalone operators** (`+`, `-`, `*`, `/`, comparisons, ...)
- **Comments** starting with `;`
- **Bracket matching** — the bracket under the cursor and its partner are highlighted; unmatched delimiters are marked in red.

Highlighting is stripped from the final submitted text so it does not interfere with parsing.

## Autocomplete

Press **Tab** to complete the current token. Candidates are drawn from four sources:

- Built-in function names
- Global environment bindings (variables you have defined)
- Table column names when the current query references a table via `from:` or `from: 'table`
- Words from history entries

Press **Tab** repeatedly to cycle through matches. While cycling, the REPL shows a compact candidate strip with source labels such as `[env]`, `[col]`, and `[hist]`. Press **Esc** to cancel.

## Script Mode

Pass a `.rfl` file path to run it non-interactively:

```bash
./rayforce analysis.rfl
```

The entire file is read into memory and evaluated as a single Rayfall program via `ray_eval_str()`. The last expression's value is printed to stdout. If evaluation produces an error, it is printed to stderr and the process exits with code **1**; otherwise the exit code is **0**.

The file does not have to be a regular file: a pipe, a FIFO or process substitution (`./rayforce <(generate_script)`) is read to EOF, and `-` as the file name reads stdin (`./rayforce /dev/stdin` does the same). A script read this way runs as a file does, and prints the value of its last expression. That differs from piping into the REPL with no file argument (`echo '(+ 1 2)' | ./rayforce`), which evaluates the input as it arrives and prints one result per balanced submission (see [Pipe Mode](#pipe-mode)). A script is at most 256 MiB, the same for a file and a stream, with no fixed limit on the number of top-level forms.

## Pipe Mode { #pipe-mode }

When the REPL starts (see [Starting the REPL](#starting-the-repl)) and stdin is not a terminal, it reads stdin line by line. Each time the brackets balance at the end of a line, the lines read since the last result are evaluated as one submission and its one result, the value of its last expression, is printed: `(+ 1 2) (+ 3 4)` on one line prints only `7`, while the same forms on two lines print `3` and `7`.

- A string literal left open at the end of a line also continues the submission: the lines up to its closing `"` are part of the string, kept as they are, blank lines, `;`, escaped quotes and lines such as `exit` or `:q` included. At EOF an unclosed string is reported once as `unterminated string`. A char literal such as `'"'` or `';'` opens no string or comment.
- A submission holds at most 4095 bytes. A longer one prints `error: input too large` to stderr once and is skipped up to its real end (the line where its brackets balance and any string it opened is closed), without running any of it; reading resumes with the next line.
- State is kept between submissions, and results are printed without a prompt.
- Colon commands (`:h NAME`, `:t`, ...) work as in the interactive REPL; `:q`, `:quit`, `exit` and `\\` stop reading.
- An error is printed to **stdout**, in line with the values, and reading goes on; it does not change the exit code.
- At EOF the process exits with code **0** (1 when the REPL followed a failed script with `-i`), unless a listener or a connection is open (with `-p` it keeps serving IPC until stopped) or timers are pending (it waits until they are spent). This differs from the interactive REPL, where Ctrl-D exits even with a listener.

```bash
$ printf '(set x 5)\nx\n:h sum\n' | ./rayforce
5
5
sum: builtin (unary), aggregate
  (sum <x: num, atom, vector or list>)
  Sum of all elements

$ printf '(+ 1 2)\n(+ 3 4)\n' | ./rayforce -f -     # script mode: last value only
7
```

Stdin that is empty or `/dev/null` gives no output and exit code 0.
