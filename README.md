# scan-engine

A port of [sane-backends](https://gitlab.com/sane-project/backends) to Android. It drives USB scanners from an app's own process over a USB file descriptor that Android's USB host API hands to the app, with no root and no `/dev/bus/usb` access.

The Engine runs in a separate process of the app that uses it. Everything that runs in that process is in this repository.

## Licence

GPL-2.0-or-later, with the SANE exception kept in every modified and new source file. See [COPYING](COPYING) and the notice at the top of each file. Vendored libraries keep their own licences:

| Directory | Version | Licence |
|---|---|---|
| `third_party/sane-backends` | 1.4.0, patched (see below) | GPL-2.0-or-later with the SANE exception |
| `third_party/libusb` | 1.0.30, unmodified | LGPL-2.1-or-later |
| `third_party/libjpeg-turbo` | 3.2.0, unmodified | IJG, BSD-3-Clause, zlib |

## Layout

- `CMakeLists.txt`: one build for Android and the Linux host.
- `backends.txt`: the backends linked into the Engine, the default of `ENGINE_BACKENDS`.
- `cmake/Backends.cmake`: `ENGINE_BACKENDS`, with each backend's source list and the sanei modules it needs.
- `src/`: Engine core: the table of linked backends, handles and the Page stream (`engine.h` documents them and the wire format); `engine_jni.c`, the JNI glue of the Android Service; `engine_conf.c`, the linked backends' confs, built in; `engine_log.c`, the log the app reads; `sanei_pio_none.c`, sanei_pio without a parallel port; `pixma_bjnp_none.c`, pixma without its network half.
- `tests/`: host tests, run by CTest.
- `android/`: Android library module: `libengine.so`, the binder contract `IEngine.aidl`, `EngineService`, the bound Service that runs the Engine in its own process, and the USB devices the backends drive, as resources for the app.
- `licensing/`: the backend allow-list and the exception-guard exemptions.
- `scripts/check-sane-exception.sh`: the exception guard.

## How it is built

The backends link statically into one library, `sane_engine`, through their `sane_<name>_*` entry points. There is no `dll` loader. The `ENGINE_BACKENDS` CMake list chooses the set; its default, in `backends.txt`, is pixma, avision, plustek, fujitsu, canon_dr, hp, hp3900, hp5400, hp5590, hpljm1005, lexmark, rts8891 and umax1220u: the USB backends whose every compiled file carries the SANE exception and that need no firmware file. `ENGINE_WITH_TEST_BACKEND` adds the SANE `test` backend; it is on for the host and Android debug builds and off for Android release builds.

There are no `.conf` files on disk either. Most backends find a USB device only through the `usb <vendor> <product>` lines of their conf, so each linked backend's upstream `<name>.conf.in` is compiled in (`src/engine_conf.c`, from a list CMake writes when it configures), and `sanei_config_open` reads it from memory when no conf file is found.

On Android, `android/` is an Android library module. The consuming app adds this repository as a git submodule and includes `android/` as a Gradle project, so the Android Gradle plugin, NDK and CMake build it as part of the app build. Release builds are arm64-v8a only; debug builds add x86_64, for the emulator.

The module also generates two resources for the app from the `.desc` files of the backends in `backends.txt` (the Gradle task `generateUsbDevices`): `xml/sane_usb_devices`, one `<device vendor-id product-id backend model>` per USB id, by which the app chooses the backend to open a USB device with, and `xml/sane_usb_device_filter`, the same ids as a USB device filter for the app's manifest. A model its backend lists as unsupported is left out; two backends that list one USB id fail the build.

The module's manifest declares `EngineService` in the process `:engine`, not exported. The app binds it and calls it through `IEngine.aidl`, which carries SANE shapes only: status codes, option descriptors and values, and file descriptors: the USB device's and each Page stream's. A handle is one open device for one Scan Job. `openUsb` opens the device behind a USB file descriptor that the app opened for that Scan Job; the Engine closes the descriptor when the handle closes, so it holds no USB device between Scan Jobs, and one USB handle is open at a time; `streamPage` blocks until the Page ends, and `cancel`, a separate call from another thread, calls `sane_cancel` once the read in progress returns. The Engine's process ends when the app unbinds the Service, so a hung backend or a handle left open by an app that died goes with it.

When it starts, the Service sets `TMPDIR` to the app's cache directory, where the backends make their temporary files. An app cannot write to `/tmp`: up to Android 14 there is none, and from Android 15 on it belongs to the shell user. Android sets `TMPDIR` in every app process itself, but only from version 13 on. See "Files" for what the backends write.

On the Linux host, it builds as a static library and three test executables. `mise.toml` pins CMake, Ninja, shellcheck and actionlint and defines a mise task for each step: `mise tasks` lists them, and `mise run <name>` runs one with the pinned tools on the PATH. A mise task runs the ones it needs first, so `mise run test` also configures and builds. `mise run lint` runs shellcheck on `scripts/` and actionlint on the CI workflow; any finding fails it. `mise run ci` runs the same steps as CI, in the same order.

The host build also needs a C compiler, Python 3 and a JDK. Python 3 generates pixma's option tables from `pixma.c`, as the upstream build does. The JDK provides `jni.h`: the host build compiles the JNI glue (`src/engine_jni.c`) without linking it, so an error there fails the host build and CI, not only the consuming app's build.

## Files

Of the linked backends, only avision needs files of its own to scan: temporary ones, in `TMPDIR` (see "Changes to sane-backends 1.4.0", item 13). Some others write files that a scan can do without, all in places that an app cannot write to:

- plustek saves calibration data under `$HOME`, or in `/tmp`, only when its option `calibration-cache` is on, and it is off by default. Without the files it calibrates for each scan. Its sheet-fed scanners are the exception: they calibrate only on request (option `calibrate`) and take the result from the files, so on Android they always scan with default values.
- hp saves calibration data under the user's home directory only when its option `calibrate` is used. A file it cannot open is a line in the log.
- plustek, from debug level 22 on, and rts8891, from level 7 on, dump image data into the working directory, which is `/` in an app and cannot be written to. plustek goes on without its files, but rts8891 crashes: keep `debug.sane.rts8891` below 7. Release builds never dump.

After an upstream update, look again for file names in the linked backends.

## Debug output

In a debug build of the Android library, SANE debug output goes to logcat, one tag per backend or sanei module. The process gets no environment from adb, so `SANE_DEBUG_<NAME>` comes from the system property `debug.sane.<name>`, which `JNI_OnLoad` reads for each linked backend and for `sanei_usb`, `sanei_config` and `sanei_thread`. A property needs no root and holds until the device restarts; the next Engine process reads it:

```
adb shell setprop debug.sane.pixma 4
adb shell setprop debug.sane.sanei_usb 5
```

`sanei_usb` above 4 also turns on libusb's own log, tag `libusb`. The Engine core logs each refusal it returns itself (a second USB handle, an unknown backend, a backend that lists no device) under the tag `engine`, at every level.

Release builds send none of it to logcat: the build type defines `NDEBUG`, which removes the property read and keeps `DBG` from printing.

## The log

In every build type, messages of level 0 and 1 also go to the app: errors, and a few facts about the device. The app calls `dump(fd, args)` on the Service's binder (`IBinder.dump`, which every binder has) with the write end of a pipe, and reads one line per message, `<backend or sanei module>: <message>`, until the Engine's process ends. A message the Engine wrote before its process died is still in the pipe. The Engine keeps no log of its own, and drops a line when the pipe is full, so a slow reader never holds a Scan Job (`engine_log_to` in `src/engine.h`).

The lines are fit for a user to share: they hold no image data, serial number or network address. Backends dump image data only at levels above 1. A device is named by its USB vendor and product id, as `libusb:android:<fd>`, or by its make and model, and some errors quote a few bytes of its answer. pixma's network half, whose messages name scanners by address and serial number, is not in the build (see "Changes to sane-backends 1.4.0", item 14). After an upstream update, read the messages of level 0 and 1 again.

## Tests

`tests/engine_host_test.c` scans with the SANE `test` backend through an Engine handle into a pipe, then reads the Page stream back. It checks headers, byte counts and byte-exact passthrough (16-bit included). It also checks three-pass Pages, Pages of unknown height, backend errors (300 of them, each in a new process, for a hang on cancel), a reader that closes the pipe early, a cancel from another thread while a Page streams, and memory that stays bounded for a 134 MB Page. The log holds the errors of the Engine and its backends and nothing of a Page, one whole line per message, and a full pipe or one whose reader is gone never holds the Engine. A pipe stands in for a USB device's file descriptor to check that the Engine closes it with its handle or on a failed open, and that a second USB handle is busy while one is open. SIGPIPE stays ignored after a Page ends, fails or is cancelled, so a reader that closes the pipe after a backend has joined its reader thread is still a write error. Every backend in `backends.txt` is linked and initialises with no device attached, and `sanei_config_open` serves a linked backend's built-in conf and none for a backend that is not linked. Every test has a 60 s CTest timeout, so a hang fails the run.

`tests/avision_reader_test.c` drives the avision backend without a scanner. It compiles `avision.c` in, puts a stub in place of the USB functions, which answers every command with success, except one the test names and the reads that meet the end of the paper, and counts or fails the libc calls that open and close files. The rest of the backend is the real one. For the reader thread, it covers a normal end, a failure before and in the read loop, a cancel, and each end of a flipping duplex front page. Each time, the reader has to end, close the pipe's write end once and leave no descriptor open, and `sane_read` has to return the status of the failure. These tests fill in the state that `sane_open` and `sane_start` leave.

For the temporary files, it opens scanners of avision's device list with `sane_open`, in a process whose `mkstemp` refuses `/tmp`: one that scans both sides of a sheet at once, one that turns the sheet over, and one for film. With the first it scans two sheets, the second one shorter, and compares every row of both sides. The scanner that turns the sheet over does so for every height from 1 to 65 rows, and for a back page that is shorter or longer than the front. A fourth scanner, which sends the two sides in stripes, scans three sheets in a row, and one after a cancel at the end of a front page. A limit on the size of files stands in for full storage: a page that writes to a temporary file ends with an error, whether nothing fits or only the last byte does not, and the next scan is whole again. A reader thread that cannot start ends the page in `sane_start`, and the next scan begins with a new sheet. No file may be left behind after a scan, after a cancel, or when the process is killed in the middle of a page. A scanner has to be closed again when no file can be made for it, or when `sane_open` fails to calibrate it after that. The stub is no scanner: it answers what a test needs to get on, so none of this says what a real scanner answers. Only the resolution and the ASIC of the one that turns the sheet over come from the log of a real one of its series.

`tests/plustek_reader_test.c` does the same for how the plustek backend ends its reader thread. Here the stub stands for the LM983x chip of these scanners: its registers, a carriage that arrives where it is sent, and image data without end. Every test opens a scanner of plustek's device list and scans as a frontend does. A cancel has to end the reader and close both ends of its pipe once when it comes while the reader waits for room in the pipe, for a USB transfer of the page or of the calibration, or for the lamp to warm up, and before the reader has begun. `sane_read` then says that the scan was cancelled, and the next scan gives the same page as one that no cancel came before. During a page, the cancel also has to send the carriage home.

The Engine sends nothing to the network, and two tests hold that. In `tests/engine_host_test.c`, the Engine opens a scanner of pixma's device list through its USB path, with a stub in place of the USB functions that find, open, ask and close it, and no network socket may be asked for. `tests/guards/NoNetworkGuard.cmake` covers the backends and paths that no test runs: it fails when an object of the host build, from the Engine or a library linked into it, refers to a function that makes a socket, sends on one or looks up a host. The only one allowed is libusb's netlink socket, on which the kernel tells of USB devices; the Android build does not link it. The guard reads the symbols of the host build, so it does not see code compiled only for Android or only in a debug build, a system call made by number, or what a library loaded at run time does. For the first of these, look at what the Android library imports: `llvm-nm -D --undefined-only libengine.so`.

## Licence guards

CI fails when:

- `ENGINE_BACKENDS` names a backend that is not in `licensing/backend-allowlist.txt`. The check runs when CMake configures the build; a host test configures with each backend the allow-list names as excluded and expects it to fail.
- An Engine source file (`.c`, `.h`, `.in`, `.kt`, `.java` or `.aidl` outside `third_party/`), committed or not yet added to git, does not contain the SANE exception text: `scripts/check-licence-notices.sh`. Git-ignored build output is skipped.
- A compiled file under `sane-backends/backend` or `sane-backends/sanei` does not contain the SANE exception text: `scripts/check-sane-exception.sh`. This includes every header and `#include`d `.c` file, read from Ninja's dependency log. A file is exempt only when it is listed in `licensing/sane-exception-exemptions.txt` with the reason, and either it is under a non-GPL permissive licence, or its header points to the opening comments of another file (fujitsu's and canon_dr's headers do): then the entry names that file (`by-reference backend/fujitsu.c`), which must carry the exception and be named in the header.

One exception-free GPL file in the Engine process would put the whole process under the plain GPL. Run the guards again after every upstream rebase: a maintainer can withdraw the exception.

## Changes to sane-backends 1.4.0

The first commit imports the three upstream trees unchanged, so `git log -p third_party/` shows every change. In short:

1. `include/sane/config.h`, `include/_stdint.h` and `include/byteorder.h`: hand-written for Android (bionic) and glibc. Upstream generates them with configure.
2. `sanei/sanei_usb.c`, `include/sane/sanei_usb.h`: `sanei_usb_set_android_fd()`. libusb skips device discovery on Android; the next device scan wraps the app's USB file descriptor with `libusb_wrap_sys_device` and registers it as `libusb:android:<fd>`. Open and close reuse that handle. A new descriptor, or -1, forgets the device behind the previous one and closes its handle, so each Scan Job's descriptor is wrapped afresh; the descriptor itself is the caller's to close.
3. `sanei/sanei_init_debug.c`, `include/sane/sanei_debug.h`: on Android, debug output goes to logcat. Every message goes to `sanei_debug_log` too, which the program provides (`src/engine_log.c`), also in a build with `NDEBUG`, where `DBG` called an empty function; such a build prints nothing.
4. `sanei/sanei_thread.c`: bionic has no `pthread_cancel`; Android uses the existing macOS path (`SIGUSR2` and `pthread_kill`).
5. `backend/test.c`: in thread mode, `finish_pass` no longer cancels the reader thread. It closes the pipe, so the reader's next write fails and the thread ends, and then joins it. The reader blocks SIGPIPE and frees its buffer on that path. `sanei_thread_kill` cancels a thread asynchronously on Linux (`SIGUSR2` and `pthread_exit` on Android), and a cancel in the reader's first `malloc` left the join waiting for ever in about 1 newly started process in 10. pixma already stops its reader this way.
6. `sanei/sanei_thread.c`: in thread mode, `sanei_thread_waitpid` sets SIGPIPE back to `SIG_DFL` only when `sanei_thread_begin` changed it from `SIG_DFL` to `SIG_IGN`. Upstream reset any ignored SIGPIPE after every join, for the whole process, so the Engine lost its own `SIG_IGN` after each Page. An app that closed the pipe before the Page's last rows or its END record then killed the Engine instead of ending the Page with a write error.
7. Build: CMake instead of autotools. pixma's generated option tables are made at build time.
8. `sanei/sanei_config.c`, `include/sane/sanei_config.h`: when `sanei_config_open` finds no conf file, it returns `sanei_config_open_builtin`'s, which the program provides (`src/engine_conf.c`).
9. `backend/avision.c`: on Android, the reader thread skips `pthread_setcancelstate` and `pthread_setcanceltype`; bionic has no thread cancellation.
10. `backend/umax1220u-common.c`: `memcmp` instead of `bcmp`, which bionic does not declare.
11. `backend/avision.c`, `backend/hp-handle.c`, `backend/hp-scl.c`, `backend/hp.h`: in thread mode, avision and hp no longer cancel their reader thread with `sanei_thread_kill` (item 5 says why); they stop it as pixma does. The reader checks a stop flag before each USB read, the cancel path closes the read end of the pipe so that a write in progress fails, and then joins the thread. avision's flag is `s->cancelled`, which `do_cancel` already set. A cancelled avision reader skips its own device cleanup, as a killed child does, because `do_cancel` releases the unit after the join. `do_cancel` now resets the duplex state that the reader reads only after the join. hp's flag is `HpProcessData.stop`, which `sane_cancel` sets for every model; it used to kill only the reader of `HP_COMPAT_OJ_1150C` models. `hp_handle_stopScan` sets the flag too, and closes the pipe before the join, not after it. A stopped hp thread returns `SANE_STATUS_CANCELLED`, which `hp_handle_stopScan` reads as `SANE_STATUS_GOOD`, the status of a killed child or a cancelled thread, so the scanner is still not reset on cancel. A reader blocked in a USB transfer stops once that transfer times out. For hp, this is at most a write and two reads, each within the libusb timeout in force: 30 s unless an earlier backend in the process set another finite value. For avision, `avision_cmd` gives up after at most three attempts, each a 30 s write, a 30 s read and two 10 s status reads: about 4 minutes. Forked mode does not change.
12. `backend/avision.c`: the reader closes the pipe's write end once, however a page ends. A forked child closes its descriptors when it exits, a thread does not, and upstream left the write end open on some paths, so in thread mode `sane_read` waited for ever: when `reserve_unit`, `start_scan` or `send_acceleration_table` failed (an empty or jammed ADF can do that), when the pipe's `FILE` or a temporary file could not be opened, and when the front page of a flipping duplex scan ended in anything but EOF, or the scan window for the back page could not be set. Now `reader_process` opens the pipe's `FILE`, runs `read_page`, which is upstream's `reader_process`, and closes the `FILE`. The call for the back page of a flipping duplex scan uses the same `FILE`. Upstream opened a second one there: the last rows of the front page, up to 4 KB, stayed in the buffer of the first and were lost, and with ADF offset compensation the descriptor was closed twice. When `read_page` fails early, it also closes its temporary files and frees its buffers. It no longer calls `fclose` with a null pointer when the file for the rear page cannot be opened. With the stop flag of item 11, a colour scan cancelled before its first read reached the colour packing with an empty buffer, and `useful_bytes` wrapped below 0: it is now 0 there.
13. `backend/avision.c`, `backend/avision.h`: temporary files go to `$TMPDIR`, or to `/tmp` when it is not set, and their names are deleted as soon as they are made, so that none is left behind, however the process ends. `sane_open` makes one for every film scanner and every scanner that can scan both sides of a sheet, and the reader makes one for each page whose ADF offset it compensates. Upstream made both in `/tmp` only, so on Android `sane_open` refused these scanners, for a scan of one side or from the glass too. Upstream also kept the name of the first one until `sane_close`, to open it for each page: the scanner now keeps its descriptor, and the reader opens a copy of that. When `sane_open` cannot make the file, or cannot calibrate a film scanner after that, it now closes the scanner before it fails; upstream left the USB device open and the handle in its list, as it still does when an earlier step fails.
14. Build: `backend/pixma/pixma_bjnp.c`, pixma's network half, is left out. `src/pixma_bjnp_none.c` takes its place and finds no scanner; no upstream file changes. pixma's `sane_open` looks for scanners on the network each time, for a scanner on USB too, and has no `local_only` flag to stop it, as `sane_get_devices` has: it sent four broadcasts on each network interface, waited at least half a second for answers and looked up the host of each scanner that answered. With the file left out, the arm64 release library imports no function that makes a socket or looks up a host. If a later pixma calls a function that `src/pixma_bjnp_none.c` lacks, the build fails when it links.
15. `backend/avision.c`: four faults of its reader, the first and the third on back pages only. Upstream's `master` still had them in December 2026.
    - The back page of a flipping duplex scan is saved as the scanner sends it, from the bottom up, and turned when it is read, row by row from the end of the file. Upstream wrote each row to its final place, counted from the height of the front page, and counted one row too many: the last row overwrote another one, and the page came out one row short. The height of the front page is no good measure either: the scanner finds the end of the sheet anew on each side, in steps of a whole read, and a longer back page overwrote rows at its top, while a shorter one began with black rows. The reader now takes whole rows from the rear file also where 1 MB, its limit for one read, holds no whole number of them. Not mended: were there a scanner that turns the sheet over and leaves it to the backend to put the colour rows together (`line_difference`), its back pages in colour would still be wrong.
    - A write to a temporary file that fails, as when the storage is full, ends the page with `SANE_STATUS_IO_ERROR`; upstream did not look, and the page came out short or garbled with a good status. `close_temp_file` finds the failure, also of the last rows, which leave the buffer only when the file is closed or read back. The back page is written while the front page is read, so it is the front page that ends with the error, after its last row.
    - Where the two sides come in stripes, the reader hides the first EOF of a sheet, because the last stripe of the back still follows. It now does so for each sheet. Upstream notes the EOF in a `static` variable, which starts anew in a forked child but not in a thread: from the second sheet on, the back page lost its last stripe.
    - `sane_start` fails with `SANE_STATUS_NO_MEM` when the reader thread cannot be started, and leaves the scanner as its other failures do. Upstream did not look, so `sane_read` waited for ever.
16. `backend/plustek.c`: in thread mode, a cancel ends the reader at whatever moment it comes, and the next scan is as after a good one.
    - `do_cancel` closes the read end of the pipe before it joins the reader, as in items 5 and 11. Upstream closed it after the join, or left it to the next `sane_read` or `sane_close`: a reader that waited for room in the full pipe never ended, and `sane_cancel` waited for ever; its `alarm (10)` does not interrupt `pthread_join`. `SIGUSR1` stays the reader's stop flag. The reader blocks it on purpose, and `usb_IsEscPressed` looks for it among the pending signals: around each transfer of image data and at each step of the calibration, but not while the carriage moves. A cancel sends the scanner the same commands as before, and now also at the full pipe, where upstream never came to send them. Over the test's stub, a cancel in the calibration left the backend at most three moves of the carriage to wait for, and at most 32 transfers when the scanner no longer answered, each within the libusb timeout in force. Forked mode keeps upstream's order.
    - `sane_start` blocks `SIGUSR1` before it starts the reader. The reader did so itself, so a cancel that came first ended the process, or was lost in one where a reader had run before and left its handler. Only where the caller had blocked the signal did it reach the reader. The thread of the option `calibrate` still starts as in upstream.
    - In thread mode, `sane_read` joins the reader before it asks for its status. The pipe's end comes a moment before the thread's, and until then the status was that of the reader before it: a whole page after a cancelled one could end with `SANE_STATUS_CANCELLED`, or a failed one with a good status, and the write end could be closed twice.
    - `sane_read` still returns `SANE_STATUS_CANCELLED` after a cancel that came before anything was read. With the read end closed, it would have been an I/O error.

## Updating upstream

1. `scripts/import-upstream.sh <name> <unpacked release>` replaces `third_party/<name>` and stages it. A plain `git add` drops the files that upstream's own `.gitignore` files match; the script adds them all and fails if any is missing.
2. Commit the import alone.
3. Reapply the changes above, then build and run the tests and the guards: `mise run ci`.

## Working on the Engine

The Engine is consumed by a proprietary Android app as the git submodule `engine/`, built in the app's Gradle build. A change reaches the app in this order:

1. Change, build and test it in the app's checkout of this repository, as one commit on top of `main` here (an upstream import is a commit of its own), and point the app's submodule at it.
2. Landing the app's branch runs `mise run ci` here and pushes the commit to `main` here, then lands the app. CI on GitHub runs after that, on a clean machine.

`main` is the only branch, there are no merge commits, and pull requests are switched off. A commit's author and committer use the project's public mailbox, `petar.popov.apps@gmail.com`, and commits are not signed. A release tag is a plain, unsigned one (`git tag --no-sign <name> <commit>`), which carries no name or address.

Every new source file starts with the notice in `src/engine.h`: GPL-2.0-or-later with the SANE exception and a copyright line. Build scripts carry the one-line notice used in `CMakeLists.txt`. This repository is public: its commits, comments and docs name no product or company.
