# XCP Master TUI Tool

> Chinese version: [README.md](README.md)

`xcp_master` is a standalone C++20 terminal UI tool targeting Windows, Linux, and macOS. It browses an A2L database and connects to an XCP-on-UDP or XCP-on-TCP slave. Its display panel and command input are separated; asynchronous polling/DAQ output is routed to the UI rather than printed over active input. It does not launch or depend on XCPlite `cpp_demo` and does not reuse source code from `examples/`. Full platform builds still depend on a Boost/A2L toolchain whose C++ ABI matches the compiler.

## Build

```powershell
cmake -S . -B build -DLIBXCP_BUILD_TOOLS=ON -DLIBXCP_BUILD_TESTS=ON
cmake --build build --config Release --target xcp_master
ctest --test-dir build -C Release --output-on-failure
```

Disable the tool with `-DLIBXCP_BUILD_TOOLS=OFF` (the default). This option is independent of `LIBXCP_BUILD_EXAMPLES` and does not enable XCPlite. When tools are enabled, CMake fetches FTXUI v7.0.3 at a pinned commit using FetchContent; it is not a submodule and is not stored in `thirdparty/`. For offline builds, set CMake's standard `FETCHCONTENT_SOURCE_DIR_FTXUI` override to a matching local checkout. The A2L bridge runtime library is copied beside the executable by the tool target. The project-owned `thirdparty/a2l-sdk` integration explicitly links Boost.Locale and uses it for A2L log timestamps; provide a Boost package built for the same compiler ABI.

When tools or tests are enabled (either `LIBXCP_BUILD_TOOLS` or `LIBXCP_BUILD_TESTS`), CMake also fetches foxglove/mcap C++ v2.2.0 via FetchContent as a URL tarball with SHA256 verification (header-only; not a submodule and not stored in `thirdparty/`). With `MCAP_COMPRESSION_NO_LZ4` and `MCAP_COMPRESSION_NO_ZSTD` defined it has zero third-party dependencies, and both recording and conversion run without compression. mcap is used only by `xcp_master`'s DAQ recording, the `xcp_mcap_export` conversion tool and their unit tests; the `libxcp` library itself does not link mcap. For offline builds, set CMake's standard `FETCHCONTENT_SOURCE_DIR_MCAP` override to a locally extracted mcap source tree (must contain `cpp/mcap/include`).

## Run

```text
xcp_master (--a2l <path> | -c <file>) [--host <IPv4> --port <1..65535>] [--transport udp|tcp] [--tcp-profile asam-v1.4|asam-v1.5|auto|auto-legacy] [--packet-alignment 8|16|32] [--module <name>] [--mode poll|daq] [--interval-ms <ms>] [--preset xcplite] [--a2l-trusted-snapshot-root <dir>] [--config <file>]
```

Either an A2L file or a project file (`-c`/`--config`) is required. Both transports may take their endpoint from command-line options or from a matching A2L declaration (`XCP_ON_TCP_IP` / `XCP_ON_UDP_IP`); see [Endpoint inference](#endpoint-inference). `--module` filters the symbol listing. The default is `--mode poll`; the poll target interval is 500 ms. `--interval-ms` is rejected in DAQ mode; DAQ timing is controlled by ECU events. The DAQ DTO layout is selected from the slave's reported capabilities; there is no `--daq-profile` option. Use `--help` for the current transport options.

TCP `auto` resolves the wire profile from real wire evidence: it builds a candidate list (the A2L TL version and `PACKET_ALIGNMENT` only *reorder* that list, they never decide it), then verifies each candidate on a brand-new connection with the real protocol stack (`VerifyTcpFramingCandidate`). The first `Accepted` candidate wins and the session is re-established on another fresh connection; the verification connections are always closed. Each attempt is reported as `被拒` (the peer answered with a protocol violation), `未决` (no protocol-level reply at all — typically a wrong address/port or a stopped slave) or `接受`. Exit codes: `0` resolved, `3` every candidate was rejected by the peer (fix the layout/alignment), `4` at least one candidate stayed inconclusive (check address, port, peer). `auto-legacy` explicitly opts into the older first-success attempts, which can affect the ECU session and do not establish a unique profile.

For TCP the tool stages the A2L into a private snapshot before the SDK parses it (`--a2l-trusted-snapshot-root`, default `<exe dir>/tmp`) and only trusts the A2L alignment when the restricted raw-text scan and the SDK endpoint facts agree. The snapshot root and every ancestor must be writable only by the current user (plus SYSTEM/Administrators); if that cannot be proven — for example on a tree that grants `Users:(F)` — the tool prints `A2L 受控快照不可信: <reason>` and keeps the A2L alignment untrusted. In that case specify `--packet-alignment` for `asam-v1.5`. This conservative limitation does not change UDP.

### Endpoint inference

With only `--a2l <path>` the tool no longer demands `--host`/`--port`. When `--transport` is *not* given, `xcp_master` loads the A2L first, builds a sniffer plan from every declared endpoint, and tries them in order: TCP framing candidates first, then UDP. Each attempt is reported (`试连 TCP 127.0.0.1:5555 AsamV14/8bit：被拒，耗时 41 ms`), the first one that produces a legal XCP reply wins, and the session is then established on that transport. Exit codes match TCP `auto`: `0` connected, `2` there was no candidate at all (endpoint configuration is incomplete — nothing was contacted), `3` every candidate was rejected by the peer, `4` at least one attempt stayed inconclusive. The failure summary names only the transports that were actually attempted, so `TCP 候选均未得到合法响应` never implies UDP was tried.

Explicit intent always wins over sniffing:

| Input | Behaviour |
| --- | --- |
| `--a2l x.a2l` | Sniff: try every A2L-declared endpoint (TCP before UDP), plus a command-line endpoint if one was given |
| `--a2l x.a2l --transport tcp` | TCP only. Without `--tcp-profile` this is equivalent to `--tcp-profile auto` |
| `--a2l x.a2l --transport tcp --tcp-profile asam-v1.4` | Use that profile, no sniffing |
| `--a2l x.a2l --transport udp` | UDP with `--host`/`--port`; the A2L endpoint is *not* used |
| `--a2l x.a2l --host 1.2.3.4` | Rejected before any connection: `--host 与 --port 必须成对出现（只给其中一个无法确定端点）` |
| `-c project.json` | The file records the transport that last actually worked, so it is replayed as-is and never sniffed |

Two A2L-level limitations are deliberate. Multiple `MODULE`s without `--module` make the declaration ambiguous, and `ambiguous` A2L endpoints are never used as sniff evidence (`A2L 的 IF_DATA XCP 存在歧义…`); several differing instances are treated the same way, because picking the wrong one connects to a different ECU without any error. *Differing* is judged on the same four elements the core uses for `SameWireTarget`: host, port, `PACKET_ALIGNMENT` and transport-layer version — two declarations that agree on the address but disagree on alignment or TL version are ambiguous too. A declaration whose instance count is above one but whose details are not expanded (legacy A2L) is also treated as ambiguous instead of trusting the first record. The transport kind is still never *decided* by the A2L alone — it only decides the order in which declared endpoints are tried.

### Project file

`-c <file>` / `--config <file>` loads a JSON project file instead of retyping the A2L path, transport, endpoint, session mode and the variable lists. The file is written by the interactive `save` command, so the normal first-run flow is: start with explicit options, register the variables you want, then `save`. The project file uses `schema_version` 1; unknown keys, wrong types, out-of-range ports, a `tcp_profile` on UDP, and a `mode` other than `poll`/`daq` are rejected with a line/column position rather than being silently ignored. Parsing is strict: no JSON comments, no trailing commas. A repeated key keeps the last value.

```json
{
  "schema_version": 1,
  "a2l_path": "C:/A2L/demo.a2l",
  "connection": {
    "transport": "tcp",
    "host": "127.0.0.1",
    "port": 5555,
    "endpoint_from_a2l": false,
    "tcp_profile": "asam-v1.5",
    "packet_alignment_bits": 8,
    "protocol_version": "1.5",
    "transport_version": "1.5",
    "preset_xcplite": false,
    "a2l_snapshot_root": null
  },
  "session": { "mode": "poll", "interval_ms": 500, "module": "demo" },
  "observe": ["demo::meas_fast"],
  "calibrate": ["demo::cal_gain"]
}
```

The `connection` block records **what the session actually ran with**, not what
the command line asked for. This matters in three places:

- `tcp_profile` is always the concrete layout (`asam-v1.5` / `asam-v1.4`). When
  you started with `--tcp-profile auto`, the profile written is the candidate
  that the wire verification accepted, never the literal `"auto"` — `auto`
  means "not decided yet", and a saved file is by definition decided.
- `packet_alignment_bits` is the alignment of that winning candidate, not the
  value you typed.
- `protocol_version` / `transport_version` come from the runtime version
  snapshots (`GET_VERSION` / `CONNECT` evidence), not from `--protocol-version`.
  If the running session never obtained authoritative evidence for a layer, the
  field is written as `null` **on purpose**: `null` makes the next load go back
  through CONNECT negotiation and re-probe, whereas writing a placeholder would
  make the version decision run on a wrong premise.

For backwards compatibility, a `tcp_profile` of `auto` / `auto-legacy` combined
with a `packet_alignment_bits` value is accepted on load: the alignment is
dropped (it is decided by the winning candidate anyway) instead of failing the
whole file on the profile/alignment mutual exclusion.

Precedence is command line > project file > built-in default, evaluated per field. An explicit CLI transport option (`--transport`, `--tcp-profile`, `--packet-alignment`, `--preset`) replaces the whole `connection` block, because mixing a CLI `--transport tcp` with a file `tcp_profile` could describe a combination that never connected. A CLI `--a2l` that disagrees with the file's `a2l_path` is an error, not a silent override.

`save [path]` refuses to run while DAQ is active (the saved endpoint must be the one the session actually uses) and refuses to overwrite an existing file; it writes to `<path>.tmp` and renames. Without an argument the default is `<exe dir>/<A2L stem>.xcp.json`. Loading a file registers `observe` symbols in the observation set and `calibrate` symbols in the calibration list, but does not start watching: symbols that no longer exist or are not admissible are reported by name and skipped, and `watch` still needs to be typed.

`session.config_source` is a read-only marker written by `save` as `"runtime"`. Loading accepts any string and ignores it: it exists so a human can tell a machine-written snapshot of an actually established session from a hand-edited intent file.

### Reusable pieces

The three decisions above are library components, not tool-private code, so other callers can reuse them without the tool's include path:

| Header | What it decides |
| --- | --- |
| `include/libxcp/transport_selection.hpp` | Which transport/protocol profile to use, given CLI intent, A2L declarations and current connection state |
| `include/libxcp/a2l_tcp_alignment.hpp` | Whether the A2L's own TCP endpoint declaration can be trusted as packet-alignment evidence |
| `include/libxcp/trusted_a2l_snapshot.hpp` | Whether an A2L file can be staged into a directory that other identities cannot modify |

They depend only on other `include/libxcp` headers; `tests/transport_selection_standalone_test.cpp` builds against `include/` alone to keep that true.

## Interactive commands

- `list [pattern]`: browse matching A2L names, 40 entries per page. This only queries the A2L database; it does not read live ECU values. The output includes fixed-event declarations.
- `list all`: retain a complete, separately browsable snapshot of all symbols matching the optional module filter in the command-result view (not truncated to the latest 512 diagnostic lines). The next command returns that view to normal results.
- `more`: show the next page from the last listing.
- `info <module::name>`: show symbol metadata, fixed/default/available event lists, and conservative read/write support status.
- `remove <module::name>`: remove a symbol from the observation set. Add or remove the selected symbol from the focused observation directory/list with F6 (Del/Backspace also removes in the Observation list).
- `read <module::name>`: read a scalar once and convert to a physical value. For a one-dimensional MEASUREMENT array, expand it in the observation directory or Observation list and activate its read-once row; the complete vector is read in eight-element chunks and displayed inline. F3 Details never reads the ECU.
- In poll mode, `watch` reads selected symbols immediately and then polls at the requested target interval. The variable preview keeps one latest timestamped snapshot per selected symbol; one-dimensional MEASUREMENT arrays are published as complete batches and can be expanded inline to inspect every element. Stopping preserves snapshots and marks them stopped. Actual cycle time depends on ECU response time and number/size of selected symbols; this is not a hard real-time frequency guarantee.
- In DAQ mode, `watch` uses Slave event-driven DTOs; no polling interval is applied. F6 admits scalar `MEASUREMENT` symbols with exactly one distinct A2L `FIXED_EVENT_LIST` event and a matching A2L `EVENT_CHANNEL`; unsupported rows show an observation rejection reason before selection. When the connected slave reports XCPlite-compatible capabilities, F6 also admits fixed-length, contiguous one-dimensional `MEASUREMENT` arrays within the static single-Entry limit. For structure measurement leaves (for example, `meas_fast.input` and `meas_fast.samples`), an INSTANCE's fixed event is propagated to its nested measurement leaves in the same module/instance, not guessed from the name. `cal.*` characteristics remain excluded from DAQ. A `CHARACTERISTIC/VALUE` that is readable in POLL is not automatically eligible for DAQ. Event ID 0 is valid; DEFAULT/AVAILABLE lists are never substituted. `watch` repeats static checks and still validates runtime ECU capabilities; eligibility does not guarantee actual ECU sampling. The default layout supports only the validated, timestamp-free standard Absolute-PID layout, FREE address-extension mode, and one DAQ list. The XCPlite compatibility path is chosen from the slave's reported capabilities, never from a command-line vendor switch; it validates runtime processor/resolution/event facts and does not imply that arbitrary slaves are supported. Array samples occupy one DAQ Entry and one DTO only: `watch` checks live Entry granularity/maximum length, ODT capacity, layout and address bounds before `FREE_DAQ` confirmation. For the generated `xcp_slave_demo` A2L, `meas_fast.samples` and `meas_slow.history` each contain eight 4-byte elements; expand their preview rows to inspect each complete received array. Eligibility at F6 is static and cannot guarantee that a connected ECU will accept DAQ configuration or produce DTOs. An incompatible DTO layout is reported before any destructive DAQ configuration; the tool never guesses a vendor branch when the layout check fails.
- Before each DAQ configuration, the tool performs local layout and capability checks. It then warns that `FREE_DAQ` clears the Slave's entire dynamic DAQ table and requires a fresh `y` confirmation. Refusal sends no destructive configuration command. Existing Slave DAQ configuration is not restored after Stop.
- During DAQ, `read`, `write`, and `remove` are refused; stop first. Observation membership is locked while DAQ is running. After DAQ stops, manual reads and the normal confirmed write/read-back flow are available again.
- `stop` then Enter: stop the active polling or DAQ session. Polling waits for any in-flight XCP command to return or time out.
- `write <module::name> <physical-value>`: request a scalar CHARACTERISTIC/VALUE write. The tool displays current and target values and asks for explicit confirmation; it then writes and reads back.
- `find [pattern]`: search A2L measurements and calibration characteristics; results appear in the observation directory (observable candidates) and the calibration directory (writable candidates). Scalar `CHARACTERISTIC/VALUE` and verified fixed-axis `CHARACTERISTIC/CURVE` points may expose write actions; other candidates show their policy reason. The command and preview search box share the active filter when the result is applied. Searching only queries A2L metadata and does not access the ECU.
- `calmark <module::name>`: add a symbol to the calibration list. Registration only records intent; it never writes to the ECU. Admission uses the same rule as `write`, so symbols that cannot be written are refused with their reason. Press F6 in the Calibration directory to register or unregister the selected symbol (silently when it is already in the desired state); the list is normally filled from the UI.
- `calunmark <module::name>`: remove a symbol from the calibration list.
- `callist`: show the calibration list with per-symbol write support.
- `save [path]`: write the project file described above.
- `record start <path>`: start MCAP recording while DAQ sampling is running (path used verbatim, never overwrites an existing file, drops the oldest frame when the queue is full); see [MCAP recording and Foxglove conversion](#mcap-recording-and-foxglove-conversion) below.
- `record stop`: stop recording, drain the queue and report written/dropped/channel statistics.
- `record status`: show recording state, path and the number of frames pushed so far.
- `help`, `quit`.

## MCAP recording and Foxglove conversion

In DAQ mode the `record` command writes event-channel observations (one event = a group of A2L-defined observable variables) to a self-describing `.mcap` file on a dedicated recorder thread. Frames cross from the DAQ decoder through a bounded queue (default 4096 frames): enqueueing is non-blocking and does no disk I/O; **when the queue is full the oldest frame is dropped and counted (lossy recording)**, so a slow disk never blocks DAQ decoding. This queue is independent of the UI preview queue.

- `record start <path>`: only available with `--mode daq` while `watch` is actively sampling. The path is used verbatim relative to the current working directory: no directory creation, no extension appending, and **an existing file is never overwritten**. A duplicate start, an empty observation list, or a failure to resolve any variable's A2L metadata refuses the whole start (fail-closed: recording with missing metadata is not allowed). If the A2L text cannot be read or is empty, the attachment is skipped with a notice.
- `record stop`: stops the recorder thread, drains the queue, writes the summary/footer, and reports statistics (frames written/dropped, channels created, disk error if any). When not recording it only prints a notice.
- `record status`: reports recording state, path and the number of frames handed over by the main side so far; written/dropped/channel statistics are final at stop. If recording already stopped itself on a disk error, it tells you to run `record stop` to finalize and see the error.
- `stop`, `disconnect`, `reconnect` and `quit` all finalize an active recording automatically (normal footer write) and report statistics. On a disk write error recording stops itself and truncates the file (no footer); the error text is surfaced via status/stop.

What the recording contains (all three per sample):

- **Raw ECU memory bytes + converted physical values + A2L memory metadata.** The message body uses the custom compact binary encoding `xcp-daq-frame` (layout version `xcp-daq-frame/1`, little-endian): the frame header carries DAQ list/ODT/timestamps/counter, and each variable stores flags, raw bytes, physical value and error text; invalid samples keep their raw bytes too.
- One channel per ODT (lazily registered on the first frame; an ODT that never fires produces no channel), with topics like `event/3/daq/0/odt/1`; Channel.metadata carries `event_channel`/`daq_list`/`odt` plus A2L event metadata (name, short name, type, cycle, time unit, max DAQ list count).
- One JSON Schema per channel: the order of `variables[]` is the decode key order; each variable records the address (raw ECU_ADDRESS, not multiplied by address granularity), address extension, data type, element width, byte order, dimensions, bit mask, conversion method (with unit), memory segment and physical limits, so values can be re-converted offline.
- A file-level `Metadata` record (named `xcp_master.recording`) stores the tool, creation time, endpoint, A2L path, session facts (max_dto/address granularity/byte order/DAQ processor and resolution; null when a query fails) and the watched list; the A2L original text is stored as an `Attachment` (skipped when unreadable, noted in the metadata).
- MCAP profile `xcp`, no compression, full summary/index; message logTime/publishTime are the host receive wall clock (nanoseconds), the XCP monotonic timestamp lives in the message body, and sequence increments independently per channel.

The recording itself uses a custom binary encoding that Foxglove cannot decode. Convert it with the standalone `xcp_mcap_export` tool (sources in `tools/mcap_export/`, built with `LIBXCP_BUILD_TOOLS=ON`) into a JSON-encoded MCAP that Foxglove recognizes directly (physical values only, lean output):

```powershell
xcp_mcap_export recording.mcap recording_foxglove.mcap
```

The converted file contains flat JSON physical values; Schema `type` values are single strings (`number`/`boolean`/`string`/`array`) for Foxglove compatibility. Invalid samples are output as `null`, which is not declared in the Schema. JS Number represents integers exactly only when their absolute value is at most 2^53. See [tools/mcap_export/README.md](../mcap_export/README.md) for the converter usage, Foxglove open/Plot path examples and precision limits.

## UI layout and keyboard

The screen has four fixed layers: a two-line status area, the main panel, a persistent command input, and a one-line context hint. The main panel has six horizontal views: **Observation directory** (`观测目录`), **Observation list** (`观测名单`), **Calibration directory** (`可标定目录`), **Calibration list** (`标定名单`), **Command results** (`命令结果`), and **Logs** (`日志`). There are no global Watch/Stop/Quit buttons; commands remain available, F5 requests stop, and F8 toggles observation sampling (stop while running, otherwise `watch`).

The Observation directory searches A2L metadata and always lists every observable candidate (measurements and read-only characteristics); the old `全部变量` / `仅采样` scope tab is gone — the sampling set now lives in the separate **Observation list** view. It is a plain overview: each row is `name | 采 | type`, where `采` marks a sampling-set member and `—` means not selected (the module is shown once in the status line as `MODULE <name>`), and the type label is abbreviated (`测量 U32`, `特性/VALUE F32`; a trailing shape is present only for non-scalars). The directory has no live value column, no inline expansion and no one-shot read. Selecting a row does not read the ECU. Pressing Enter or F3 opens metadata-only details: full symbol name, A2L category, base type, data shape, element width, and static capability reasons. Details do not show live samples or issue ECU requests. F6 toggles observation membership without starting sampling; enter command mode with F7 and run `watch` (or press F8) to start. F4 only shows a hint: calibration forms live in the Calibration list. Esc closes the current modal step. While a modal is open, background views and the command input cannot receive events.

The Observation list shows exactly the symbols added to the observation set (`watch` / F6) and nothing else, so browsing candidates and watching live values are separate screens. It is the only place where live values are shown and arrays are expanded: rows carry the current value, sampling and calibration markers, and type. Keys: ↑/↓ select, Enter expands/collapses a parent row or triggers an explicit read-once on a scalar/action row, F3 opens read-only details, F6/Del/Backspace removes the symbol from the observation set (refused while DAQ is running — stop first), PgUp/PgDn page, F2 switches views. An empty list shows a placeholder pointing back to the directory (F6 to add). Live samples refresh the list incrementally without rebuilding the whole table.

The Calibration directory lists every statically writable characteristic from the current A2L search candidates (scalar `CHARACTERISTIC/VALUE` and verified fixed-axis `CURVE` points) as a plain overview: each row is `name | 已登记 | type`, with `—` meaning not registered and no live value column. Keys: ↑/↓ select, Enter/F3 opens metadata-only details (never writes), F6 registers or unregisters the selected symbol in the calibration list (same semantics as `calmark`/`calunmark`; no form is opened; the Calibration list refreshes to match), F4 only shows a hint pointing to the Calibration list, PgUp/PgDn page, F2 switches views. Opening the calibration form never writes until explicit confirmation.

The Calibration list lists exactly the registered calibration objects (`calmark` / F6 in the Calibration directory) and never issues ECU writes by itself. Its rows are rebuilt on demand — when the view is entered (with F2 or by clicking its tab), when a symbol is registered or removed (F6 in the Calibration directory, or `calmark`/`calunmark`), and when a new sample arrives while the view is visible — so the 198k-row directory hot path is not affected. Each row shows the qualified name, A2L category, base type, data shape, and the latest sampled value; a symbol that disappeared from the A2L is still listed and marked `A2L候选已失效`, so it can be cleaned up. Keys: ↑/↓ select, Enter/F4 opens the calibration form, Del moves the symbol out of the list, F6 toggles observation membership, F3 opens read-only details, PgUp/PgDn page, F2 switches views. The same list is what `save` writes to the `calibrate` field of a project file.

The UI starts in **preview mode** with focus on the Observation directory list. Tab/Shift+Tab cycle only between its search box and list; they cannot reach the command input. F2 cycles Observation directory, Observation list, Calibration directory, Calibration list, Command results, and Logs without changing input mode. The view tabs are also clickable: clicking a tab switches to that view exactly like F2, and entering the Observation list, Calibration directory or Calibration list always rebuilds its rows from the current state. In the Observation directory Enter opens read-only details and F6 toggles observation membership; in the Calibration directory Enter opens read-only details and F6 toggles calibration-list registration; F4 only shows the guidance hint in either directory. In the Observation list Enter expands/collapses a symbol or activates an explicit read-once row; F3 opens read-only details in every variable view. F8 toggles observation sampling globally (stop while running, otherwise watch); F5 requests stop. F7 explicitly enters **command mode** from any view. There, ordinary characters are entered as command text, ↑/↓ browse command history, and Enter submits; after a successful submission the command box remains active. Esc leaves command mode without submitting or clearing an unfinished draft, returns to the previous variable list, and F7 can reopen that draft. Plain `:`, `m`, and `c` are not operation shortcuts; the previous Ctrl/Command/Alt+A/S bindings are removed. In a modal, navigation and F7 do not reach the background (F8 is swallowed there too); Esc closes/cancels it, and F5 cancels any pending confirmation before requesting stop. The UI requires an interactive terminal; below 80×24 it keeps command/status areas available but disables variable details and dangerous confirmations. Function keys may be intercepted by OS, terminal, or laptop Fn settings: verify F2–F8 delivery in the target terminal.

Writes still follow the same conservative validation, pre-read, default-cancel confirmation, write, and read-back path as the `write` command. The modal confirmation shows the full symbol and current/target values (or the `FREE_DAQ` consequence/profile). Only `Y/y` confirms; `N/n` or Esc cancels, Enter is not an acceptance, F5 cancels and requests stop, and other input is swallowed. A stop/cancel processed before dispatch revokes authorization; an XCP command already in flight cannot be undone. Ordinary commands are not queued while another is running; a rejected submit keeps its text in the input for retry, while `stop` and `quit` are prioritized. Asynchronous results with an outdated search revision are discarded, preserving the newer draft and current list; valid candidate-list updates are deferred while a modal is open and applied after it closes. Result/log buffers retain at most 512 lines; `list all` uses a separate complete snapshot.

## Safety and capability limits

A2L presence and the A2L `READ_WRITE` flag are metadata, not proof that a connected ECU permits access. Reads/writes are conservatively refused for unknown widths, bit fields, addresses outside the 32-bit XCP range, incompatible address granularity, or A2L/ECU byte-order disagreement. Scalar writes are limited to invertible `CHARACTERISTIC/VALUE`; fixed-axis `CHARACTERISTIC/CURVE` writes are limited to a validated single point. Both require explicit confirmation plus static A2L and runtime XCP page permission. One-dimensional MEASUREMENT arrays can be sampled as complete snapshots in POLL and read once from the expanded preview; each read is transferred in eight-element chunks while the UI displays the entire vector. Details are metadata-only and never issue an ECU request. DAQ arrays are restricted to explicitly selected XCPlite and a validated fixed contiguous one-dimensional MEASUREMENT that fits in one Entry and one DTO; generic-profile arrays and split-ODT arrays remain unsupported. An array DTO is published as a single complete snapshot only after every element converts successfully; failed samples retain the last valid snapshot marked stale. ECU-side protection can still reject writes; the tool does not invent or automatically run a Seed&Key algorithm. The local command mutex cannot prevent the ECU or another XCP master from switching pages between the final permission check and WRITE; post-write checks can detect some changes but cannot undo a write that reached a different page.

DAQ is deliberately not advertised as compatible with arbitrary XCP slaves. Unknown/unverified DTO headers, timestamp modes, missing/ambiguous event declarations, insufficient resources, or mismatched runtime facts are rejected rather than decoded speculatively. The generic profile does not use XCPlite's proprietary DTO marker, first-ODT timestamp convention, or timestamp unit mapping. Contiguous fixed one-dimensional arrays have been verified only in the explicitly selected XCPlite profile with whole-Entry/whole-DTO routing; no generic array support or cross-ODT array reconstruction is implied. Only verified fixed-axis CURVE single points are supported for calibration, not arbitrary curves, MAPs, structures, static PREDEFINED DAQ, page switching, or automatic ECU management. CAN remains outside this tool's supported scope.

Only connect to an ECU for which you have authorization. Use a non-critical calibration value for manual write testing and follow the ECU owner's procedure for restoring it. Automated tests do not constitute validation against every ECU; manual Slave validation is optional and was not part of the build/test suite.
