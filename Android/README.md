# Android applications on XenevaOS

XenevaOS runs unmodified Android apps (APKs) as ordinary XenevaOS
windows. This doesn't use Waydroid, which needs the Linux kernel itself
(binder, namespaces, cgroups). Instead, XenevaOS's kernel answers the Linux
system calls that Android's own binaries make, as Google's Fuchsia does
with Starnix. AOSP's user space (bionic, ART, the framework) runs on top,
with its hardware layers pointed at XenevaOS's compositor, GPU, sound and
video decoder.

The work builds on the Linux guest layer already in the kernel:

| Part | Location |
|---|---|
| AArch64 ELF loader, with `PT_INTERP` | `KernelAA64/loader_elf.c` |
| Syscalls | `KernelAA64/Hal/linux_abi.c` |
| Memory semantics | `KernelAA64/Hal/linux_mm.c` |
| Signals | `KernelAA64/Hal/linux_signal.c` |
| fork, execve, wait4, waiting | `KernelAA64/Hal/linux_proc.c` |
| `/proc` and `/sys` files | `KernelAA64/Hal/linux_procfs.c` |
| Shared memory objects (memfd, binder areas) | `KernelAA64/Hal/linux_shm.c` |
| System properties | `KernelAA64/Hal/linux_props.c` |
| Long file names on FAT (Android's file names) | `KernelAA64/Fs/Fat/` |
| Binder IPC | `KernelAA64/Ipc/binder.c` |
| XenevaOS desktop windows for NDK programs | `Android/xewin/` |
| Java programs on ART, `xeneva.graphics` | `Android/java/` |
| Linker namespaces, public libraries | `Android/config/` |
| Image extraction, ART boot image, host log | `Android/tools/` |

## Milestones

### 1. Bionic programs (done)

Android's C library (bionic) must start and run: its start-up, the Scudo
allocator, threads, futexes, time, files, epoll, signals.

**Done:**

- **Auxiliary vector:** `AT_SECURE`, real `AT_RANDOM` bytes, HWCAP from the
  CPU's ID registers, `AT_PLATFORM`.
- **Memory:** demand-paged anonymous memory. Areas come first and pages
  arrive on first touch, from user code or from the kernel copying into the
  guest. This covers `PROT_NONE` reservations, `MAP_FIXED`,
  `MAP_FIXED_NOREPLACE`, address hints, `mprotect`, `munmap`,
  `madvise(DONTNEED / FREE)` and `MAP_POPULATE`.
- **Top Byte Ignore for user space:** `TCR_EL1.TBI0`. Scudo tags its
  chunk-header pointers, as on Linux.
- **Tagged-address prctl:** refused for now, so bionic keeps heap pointers
  untagged.
- **Directories and polling:**
  - `getdents64` through the VFS directory reader
  - `openat(O_DIRECTORY)`
  - arm64 `epoll_event` layout
  - eventfd readiness
  - `epoll_wait` and `ppoll` that wake within 2 ms
- **Signals:**
  - `rt_sigaction`, `rt_sigprocmask`, `sigaltstack`, `kill`, `tkill`,
    `tgkill`, `rt_sigpending`, `rt_sigreturn`
  - delivery through the arm64 `rt_sigframe`
  - a sigreturn trampoline page in place of Linux's vDSO

- **Dynamic programs:** the kernel loads the program's interpreter (Android's
  own `/system/bin/linker64`), which maps `libc.so`, `libm.so` and `libdl.so`
  from the system image. File mappings are private copies placed anywhere or
  `MAP_FIXED` over a reservation. Also `pread64`, `fstatfs`, `st_dev`/`st_ino`,
  and `readlink` of `/proc/self/exe` and `/proc/self/fd/N`.
- **Processes:**
  - `fork` and `vfork` copy the address space page by page.
  - `execve` loads into a new address space; close-on-exec descriptors close.
  - `wait4` (with `WNOHANG`) reads exit statuses from a table of children.
  - `getppid`, and exit codes or the ending signal reported as Linux does.
  - A process's main thread has its pid as tid, as bionic expects.
- **Waiting:** a blocking syscall sleeps with its `svc` re-armed and runs again
  when woken or at its next time slice: `epoll_wait`, `ppoll`, `wait4`,
  binder reads.
- **Signals:**
  - Faults become SIGSEGV (`SEGV_MAPERR` / `SEGV_ACCERR` with `si_addr`),
    SIGBUS, SIGILL, SIGTRAP or SIGFPE. A blocked or ignored fault signal takes
    the default action.
  - Delivery also when the scheduler resumes a preempted thread, so a busy
    loop sees a signal within a tick.
  - FP/SIMD registers travel in the frame (`fpsimd_context`), both ways.
- **`/proc` and `/sys`, generated when opened:**
  - `/proc/self` (or `/proc/<pid>`): `maps`, `stat`, `status`, `cmdline`,
    `comm`
  - `/proc`: `cpuinfo`, `meminfo`, `uptime`, `version`
  - `/sys/devices/system/cpu`: `online`, `possible`, `present`
  - `pthread_getattr_np` finds the main thread's stack through them, and
    `sysconf` and `sysinfo` report the real CPU count and memory.

**Tests:** built with the NDK by `Android/tests/build.sh` (NDK r27c) and run
in QEMU:

| Test | Covers | QEMU |
|---|---|---|
| `abitest.elf` | static bionic: auxv, memory, threads, files, epoll, signals | 17/17 |
| `dyntest.elf` | linker64, libraries, `dlopen`, fork + exec of Android's `sh` + wait | 6/6 |
| `sigtest.elf` | fault signals, FP state, busy-thread signal, kill, status | 8/8 |
| `proctest.elf` | `/proc`, `/sys`, main thread stack, CPU and memory counts | 8/8 |
| `bindtest.elf` | binder: registry, lookup, calls, descriptors, oneway, death | 7/7 |
| `shmtest.elf` | memfd: shared mappings, across fork, private copies, seals | 7/7 |
| `smtest.elf` | properties, Android's servicemanager, `service list` / `check` | see below |

```
Scripts/Linux/build_and_run_qemu.sh --llvm --headless --resolution=1024x768 \
    --initrd-size-mb=200 --apps=Init --term -- dyntest.elf
```

`--term` leaves `Resources/resources/shell.cnf` and a terminal build of
`init.exe` behind. Delete the first and rebuild `Process/Init` afterwards.

**Still open:** untagging tagged pointers in syscalls, the rest of `/proc`
(`fd/`, `task/`), process groups and sessions beyond stubs.

### 2. Android's kernel pieces (in progress)

- **Binder IPC (done):** `/dev/binder`, `/dev/hwbinder` and `/dev/vndbinder`,
  each with its own context manager.
  - The protocol is the Linux driver's (version 8): `BINDER_WRITE_READ` with
    transactions, replies and their scatter-gather forms.
  - Object translation: binders, handles, file descriptors, fd arrays, and
    buffers with parent fix-ups.
  - Reference counting toward the owner (`BR_INCREFS` / `BR_ACQUIRE` /
    `BR_RELEASE` / `BR_DECREFS`).
  - Oneway calls ordered per node, death notifications, looper spawning, and
    the security context for `servicemanager`.
  - A thread waiting for work sleeps and is woken when work is queued for it.
  - `bindtest.elf` checks it. A round trip takes about 1.9 ms in QEMU: a woken
    thread waits for the next scheduler tick.
- **Shared memory (memfd, done):**
  - `memfd_create` objects support `ftruncate`, `fallocate`, read/write,
    `pread`/`pwrite`, `lseek` and seals.
  - `MAP_SHARED` maps the object's own pages, so every process that maps it
    sees the same bytes, including after fork and when the descriptor is
    passed through binder. `MAP_PRIVATE` copies.
  - A mapping keeps its pages after the descriptor closes. munmap, exec and
    exit only detach them.
  - Binder's receive areas use the same objects.
  - ashmem (`/dev/ashmem`) is not done; current Android uses memfd.
- **System properties (done):**
  - **Reading:** `/dev/__properties__` is bionic's read-only property area,
    in its single-file layout. The kernel builds it on first use from
    XenevaOS defaults and the image's `build.prop` files (system, system_ext,
    vendor, product).
  - **Setting:** the v2 property service protocol on
    `/dev/socket/property_service` updates the shared area with bionic's
    lock-free order, so other processes see changes. `ro.*` properties are
    write-once.
- **Logging (done):** liblog's records on `/dev/socket/logdw` and libbase's
  `/dev/kmsg` lines are printed to the serial log.
- **Android's servicemanager (done):** `smtest.elf` acts as a minimal init. It
  starts `/system/bin/servicemanager` from the system image. servicemanager
  becomes the binder context manager and sets `servicemanager.ready`, and
  Android's own `service list` prints:

  ```
  Found 1 services:
  0	manager: [android.os.IServiceManager]
  ```
- **What made that possible:**
  - **File names:** long file name support in the FAT driver (Android's file
    names are not 8.3).
  - **Kernel calls:**
    - `timerfd`
    - `mremap`, including `MREMAP_FIXED` for the linker's CFI shadow
    - `rt_tgsigqueueinfo` (bionic's `abort`)
    - pipe reads that wait for writers, and O_NONBLOCK
  - **SELinux:** a permissive selinuxfs. libselinux needs one mounted.
    `deny_unknown` is 0 and no classes exist, so every access check passes
    while XenevaOS has no policy.
  - **Generated files:** `/proc/self/attr/current`.
- **Still open:** ashmem (current Android uses memfd), the property
  `persist.*` store, and a real init that reads `.rc` files.

### A first GUI: NDK programs in XenevaOS windows

An Android NDK program can open a window on the XenevaOS desktop. It uses
`Android/xewin`, a small C library built with the NDK.

- **How it works:** the library speaks DeodhaiXR's own window protocol: a
  CREATEWIN message through `/dev/postbox`, then the window's shared info
  block and pixel buffer.
- **The native gate:** the few XenevaOS calls it needs (thread id, shared
  memory, device control) are Linux syscall numbers from `0x8000`. The kernel
  forwards only a whitelist (`AuXenevaGateCall` in `KernelAA64/Hal/systable.c`).
- **The demo:** `Android/apps/ndkdemo` is linked dynamically against the
  system image's bionic, so Android's `linker64` loads it. It has:
  - Roboto text drawn with stb_truetype
  - live system information and an animation
  - its own title bar, close button and dragging
  - a launcher tile, "Android NDK"
- **Tested in QEMU:**
  - the window appears on the desktop and animates at about 28 fps
  - keys reach the program
  - pointer input could not be injected in the headless run, so clicking
    still needs a check on a real display

```
Android/apps/build.sh     # -> Resources/resources/ndkdemo.elf
```

For an automated run, Init starts the program named in `/autorun.cnf`
(`ndkdemo.elf`) once the desktop is up. Delete the file afterwards.

Starting from the desktop works because of two Linux-layer details. A
program launched there has no stdio: bionic reopens descriptors 0–2 on
`/dev/null`, which the Linux layer generates, and Linux's lowest-free
descriptor rule applies to `open`.

### 3. The Android runtime (ART) (in progress)

**Done:** Android's own ART runs Java programs on XenevaOS.

- **What runs:** `dalvikvm64` from the ART APEX, with the core libraries
  (`core-oj`, `core-libart`, okhttp, bouncycastle, apache-xml, ICU4J), ICU
  data and time-zone data.
- **Boot image:** `Android/tools/bootimage.sh` builds one by running Android's
  `dex2oat64` on the host under `qemu-aarch64`. It takes about a minute and
  makes 32 MB. The core libraries run compiled and a Java program starts in
  seconds; without the image ART falls back to "imageless" running, which
  takes minutes.
- **Null checks:** ART's implicit null checks work (SIGSEGV, ART's handler,
  NullPointerException).
- **Launcher:** `artrun.elf` gives dalvikvm the environment Android's init
  would: APEX roots, the boot class path, library paths.
- **Kernel additions:**
  - `rt_sigtimedwait` (ART's signal catcher)
  - the scheduling calls
- **Configuration** (`Android/config`):
  - **Linker:** XenevaOS's `ld.config.txt`. It has a default namespace, an
    exported `system` namespace, and the `com_android_art` /
    `com_android_i18n` namespaces nativeloader asks for. Each links back to
    the default namespace, so one bionic and one libart are shared.
  - **Public libraries:** a trimmed `public.libraries.txt`.

**A Java app with a XenevaOS window:** `Android/java`.

- **`xeneva.graphics`:** `Window`, `Canvas` and `Event`. Java decides what to
  draw; `libxecanvas.so` (JNI, built with the NDK) fills the pixels of a
  DeodhaiXR window through `Android/xewin`. It draws rectangles, gradients,
  rounded rectangles, antialiased circles and rings, and Roboto text.
- **Where the library lives:** `libxecanvas.so` is a platform public library,
  as `libandroid` is for Android apps, so an app's class-loader namespace
  reaches it.
- **`xeneva.demo.JavaDemo`:**
  - its own title bar, close button and dragging
  - live runtime information and a clock
  - bouncing balls whose physics is Java code; a click adds one
- **Launching it:** the launcher tile "Java on ART" runs
  `artrun.elf xeneva.demo.JavaDemo`. In QEMU its window is up 8 s after
  launch, animates, and receives keys.

**Next:**

- **The JIT:** needs memfd double mapping, which XenevaOS supports.
- **`app_process` with the framework jars:** `framework.jar` and
  `libandroid_runtime`.
- **Zygote, then system_server:** ActivityManager, PackageManager,
  WindowManager.
- **Real APKs:** see the APK host below; the full path still needs
  zygote, system_server and SurfaceFlinger (milestone 4).

### Real APKs: the APK host (works)

`xeneva.apphost.AppHost` (`Android/java/src/xeneva/apphost`) runs an
unmodified APK in one `app_process`, without system_server or
SurfaceFlinger:

```
apprun.elf xeneva.apphost.AppHost /apps/DeskClock.apk DeskClock
apprun.elf xeneva.apphost.AppHost /apps/EasterEgg.apk paint.PaintActivity
    [--size WxH] [--dpi N] [--headless [--ticks N] [--strokes]]
```

- **The app process:** Android's own `ActivityThread` does an app
  process's work. AppHost plays system_server's part around it: it binds
  the application (LoadedApk, Application, the APK's content providers),
  then launches, starts and resumes activities. Activities the APK starts
  in itself stack up; Back and finishing pop them.
- **System services:** stand-ins in the process (`Services.java`).
  `ServiceManager`'s cache answers every name. Each interface call returns
  a neutral value unless an answer is given: window and display manager,
  activity task manager, package manager (from the APK), audio, settings,
  content providers with empty cursors.
- **SurfaceFlinger's name:** an in-process binder registered as
  `SurfaceFlingerAIDL`. It gives every `SurfaceSession` a connection and
  every Choreographer a display event connection. Vsync events go over an
  AF_UNIX socket pair (the receiver's BitTube). No surface is ever asked
  of it.
- **Drawing and input:** each window has a real ViewRootImpl (layout,
  invalidation, input stages). AppHost draws the view tree in software
  (Skia) into a XenevaOS window whenever it changed. Mouse input becomes
  touch events and PS/2 scancodes become key events, both through the
  ViewRootImpl.
- **App data:** `/data/data` and `/data/user` live in memory (the kernel's
  datafs: shared memory objects behind memfd descriptors), so SQLite and
  SharedPreferences work. Nothing persists across a reboot yet.
- **Tested:** AOSP Clock (DeskClock, AndroidX) and the Android 15 Easter
  Egg's Paint draw and run on the QEMU desktop. Paint takes touch strokes.
  Launcher tiles: "Clock", "Android Paint", "Android Music", "Gallery".
- **Headless checks:** `--headless --ticks N` prints the last frame as
  numbered base64 PNG lines (`[shot] N ...`) on the serial console.
  `--tap X,Y` (repeatable) taps there, one every 60 ticks.
- **Compiled apps:** `Android/tools/appoat.sh` runs dex2oat on the host
  (qemu-user) for every APK in `../toolchains/apks`. It writes
  `/apps/oat/arm64/X.odex`, so ART neither verifies nor interprets the
  app at each start.
- **Compatibility changes:** AppHost reads the platform's
  `compatconfig/*.xml` and gives the app the changes disabled for its
  target SDK, as system_server does. Without them an app targeting SDK 30
  got SDK 35's rules; DeskClock's alarm switch crashed on PendingIntent
  mutability.
- **Launch timing:** AppHost prints milliseconds since process start
  at "created", "resumed" and "app on screen".

#### Gallery (Fossify, from F-Droid)

```
apprun.elf xeneva.apphost.AppHost /apps/Gallery.apk SplashActivity
```

Launcher tile: "Gallery", with the app's own icon (its adaptive vector
icon rendered to BMP). The "Clock" tile uses DeskClock's own icon.
Fossify Gallery 1.14.3 (`org.fossify.gallery`, F-Droid, signed by
Fossify) runs unmodified: Material UI, album grid with thumbnails (Glide),
album contents, full-screen photo view.

- **Media:** the media store scans all of XenevaOS's storage: the RAM-disk
  root and any other mounted volume (`/a` … `/z`). It skips Android's
  trees, `ICONS` and `APPDATA` (XenevaOS's UI images). Gallery shows
  every folder that holds images. Files directly in the storage root
  (XenevaOS's wallpapers) are not shown, which appears to be Gallery's own
  behaviour (inherited from Simple Gallery) rather than ours.
- **Native libraries from the APK:** AppHost sets
  `ApplicationInfo.primaryCpuAbi`, so `LoadedApk` adds
  `APK!/lib/arm64-v8a`. Libraries an APK keeps uncompressed
  (`extractNativeLibs="false"`, the default since Android 6) load from
  there.
- **Public NDK libraries:** `libjnigraphics`, `libandroid`,
  `libnativewindow`, `libsync`, `libEGL` and `libGLESv1_CM/v2/v3` are now
  in `Android/config/public.libraries.txt`. The WebP and GIF decoders
  link against them; the GL drivers only load if EGL is initialised.
- **Selections:** the media provider parses SQL WHERE clauses (AND, OR,
  NOT, parentheses, IN, LIKE, GLOB, IS [NOT] NULL, comparisons). Gallery
  filters by extension with `_data LIKE ? OR …`.
- **IME tracker:** Android 15 logs each keyboard show/hide under a token
  from `IImeTracker.onStart`. AppHost answers with one; a null token
  crashed Gallery's album tap.
- **Tested (QEMU, headless taps):** album grid → album → photo
  (`musicbk.jpg` full screen with Gallery's toolbar).

#### Music and storage

AOSP Music (`Music.apk`, Android 15) plays through XenevaOS's sound
device:

```
apprun.elf xeneva.apphost.AppHost /apps/Music.apk AudioPreview --view /music
```

Launcher tile: "Android Music". Android 15's Music is its player dialog,
`AudioPreview` (the browser and picker are empty in AOSP).
`--view URI|PATH` starts the activity with `ACTION_VIEW`; a folder
stands for its first audio file.

- **MediaPlayer:** `Android/java/jni/xemedia.c` is built as
  `/system/lib64/libmedia_jni.so`, in place of Android's.
  - MediaPlayer's class loads it and `JNI_OnLoad` registers all 49 native
    methods. MediaPlayer's Java side (listeners, events, PlayerBase) is
    Android's own.
  - The source is mapped read only: a RAM-disk file maps its own pages.
  - MP3 uses minimp3, the same as the Accent player. Each frame is
    indexed when prepared, which gives exact durations and frame seeks.
    WAV supports PCM 8/16/24/32-bit and float.
  - Output goes to `/dev/sound`: 48 kHz stereo, 4096-byte blocks, linear
    resampling for other rates. The player thread registers itself,
    since the sound layer keys clients by thread.
  - Prepared, completion, seek-complete and error events go to
    `postEventFromNative`, as libmedia's listener does.
  - Other classes of Android's libmedia_jni (MediaCodec, extractors, the
    metadata retriever) are not provided.
- **audioserver's names:** `media.audio_policy` and `media.audio_flinger`
  are in-process binders that answer every call "OK, zero/empty".
  AudioSystem's native side otherwise waits forever for them;
  `requestAudioFocus` stuck on audio product strategies.
  `IAudioService.requestAudioFocus` answers granted.
- **Storage (`Storage.java`):**
  - StorageManager has one volume, XenevaOS's root `/`, so
    `Environment.getExternalStorageDirectory()` and app-specific dirs
    work. Paths are not translated.
  - `content://media` is a ContentProvider in the process. It scans
    `/music` (audio) and `/image` (images), reading ID3v2/ID3v1 and RIFF
    INFO tags and durations from Xing headers or bit rate.
  - It answers audio media, albums, artists, images and files queries
    with MediaStore's columns, simple selections (`col op ?|literal`
    joined by AND), sort orders with LIMIT, and read-only `openFile`.
- **Storage (Android names):** Android's shared-storage paths are
  XenevaOS's root. The kernel strips `/storage/emulated/0` (and
  `/sdcard`, `/storage/self/primary`, `/mnt/sdcard`) from every path a
  guest passes (`linux_storage_alias` in `copy_user_str`).
  - `/storage`, `/storage/emulated`, `/storage/self` and `/mnt` stat as
    folders, for path walks.
  - A directory opened by one of these names lists XenevaOS's files
    without Android's own trees (system, apex, vendor, product, apps,
    data, …), as real shared storage would. Apps that crawl storage
    (Gallery's first-run walk) stay out of them.
  - `mkdir` with a missing parent returns `ENOENT`. Before this fix the
    FAT driver created the last component at the root.
- **Kernel:** a Linux thread can call `ioctl` on `/dev/sound`:
  register/unregister as a player, volume and mute, with XenevaOS's
  codes and control block (`linux_sound_ioctl`). A second registration
  replaces the first.
- **Tested (QEMU, virtio-sound recorded with
  `XENEVA_QEMU_AUDIO=wav,path=out.wav`):**
  - The recording matches `folk.wav` (correlation 1.0) and keeps real
    time: 120 s of audio arrives at 120 s.
  - The level follows the XenevaOS master volume.
  - The dialog shows the title and artist from the media store.

Kernel fixes this needed (`KernelAA64/Hal`):

- **x6:** Linux syscall results go to x0 only. x6 is XenevaOS's native
  return register, and writing it clobbered compiled Java code after
  every `rt_sigreturn` (ART's suspend checks).
- **Faults:** concurrent faults on the same new page are retried, not
  signalled.
- **Crash-handler thread:** threads cloned without `CLONE_FILES` cannot
  close the process's descriptors. bionic's crash handler closes 0..1023
  in what it believes is its own copy.
- **futex:** `FUTEX_WAIT_BITSET` deadlines are absolute.
- **New calls:** socketpair; fcntl record locks; fsync; rename; unlinkat.

`Android/tests/memtest.c` checks the mechanisms ART leans on:
- registers across signals, faults and blocking syscalls;
- concurrent first touch;
- madvise and mprotect;
- mapping bookkeeping.

`runall.elf` runs every test in one boot.

### 4. Graphics

- **Windows:** a composer layer that hands each Android window to
  DeodhaiXR as a XenevaOS window.
- **Buffers:** gralloc on GPU-visible buffers.
- **OpenGL ES 2/3:** SwiftShader first. A real ES 3 driver for the GC7000
  needs a shader compiler and is a large project of its own.

### 5. Devices

| Android side | XenevaOS side |
|---|---|
| Input (touch, keys) | Android's input system |
| Audio HAL | `/dev/sound` (MediaPlayer done in AppHost; AudioTrack, AAudio open) |
| MediaCodec (Codec2) | `/dev/vpu`, the G1 stateless H.264 decoder |
| Networking | XenevaOS sockets |

### 6. Apps

- APK installation through PackageManager.
- A launcher tile per Android app.
- F-Droid or microG, since there are no Google Play Services.

## Building the Android pieces

```
Android/tools/extract.py PARTS ROOT /system/bin/servicemanager apex:com.android.art ...
Android/tools/bootimage.sh   # ART boot image into ROOT/system/framework/arm64 (qemu-user)
Android/tests/build.sh       # test programs; stages ROOT and Android/config into Resources
Android/apps/build.sh        # ndkdemo.elf
Android/java/build.sh        # java/hello.dex, artrun.elf, libxecanvas.so (JDK 21, d8)
```

ROOT defaults to `../toolchains/android-root`; the JDK, the Android SDK
build-tools (d8) and the NDK live in `../toolchains` too.
`Scripts/Linux/build_imx8mp.sh` runs the three build scripts and packs the
result. The test programs stay out of the hardware image.

## Building the tests

The NDK lives outside the repository, at `../toolchains/android-ndk-r27c`;
set `ANDROID_NDK` to use another one.

```
Android/tests/build.sh   # -> Resources/resources/abitest.elf ... memtest.elf, runall.elf
```

`--term -- runall.elf` runs them all in one boot. The APKs AppHost runs
come from `../toolchains/apks`; `Android/java/build.sh` copies them to
`/apps`.

__*NOTE: Document has been generated using Claude Code and verified against the source code and generated output result*__
