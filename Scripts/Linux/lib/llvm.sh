#! This script is not meant for execution, so no need for execution permission or shebang.

printf "${STY_CYAN}compiling Xeneva for AArch64 using LLVM/Clang.${STY_RST}\n"

# Some distro packages install the LLVM tools only under a versioned
# directory (for example llvm-ar-14), while the Makefiles invoke llvm-ar.
# Follow clang's own tool lookup so the LLVM build does not depend on a
# caller-specific PATH.
if ! command -v llvm-ar >/dev/null 2>&1 && command -v clang >/dev/null 2>&1; then
    LLVM_AR_PATH="$(clang --print-prog-name=llvm-ar 2>/dev/null || true)"
    if [ -x "${LLVM_AR_PATH}" ]; then
        PATH="$(dirname "${LLVM_AR_PATH}"):${PATH}"
        export PATH
    fi
fi

# Target board for the bootloader + kernel (qemu_virt, rpi3, rpi5 or imx8mp;
# clean passes BOARD too: imx8mp builds in its own obj-imx8mp trees). The
# Raspberry Pi flows (build_rpi3.sh, build_rpi5.sh) set BOARD and
# SKIP_BOOTAA64=1, since the Pi boots through LittleBoot (kernel8.img)
# instead of the EFI loader.
BOARD="${BOARD:-qemu_virt}"

# EFI bootloader
if [ "${SKIP_BOOTAA64:-0}" -eq 0 ]; then
    ( cd ../../BootAA64 && make BOARD="$BOARD" clean && make BLEED="${BLEED:-0}" BOARD="$BOARD" llvm )
fi

# AArch64 kernel
( cd ../../KernelAA64 && make BOARD="$BOARD" clean && make BLEED="${BLEED:-0}" GPUSRV="${GPUSRV:-0}" SOAK="${SOAK:-0}" DEBUG_ALLOC="${DEBUG_ALLOC:-0}" WEIGHT_CACHE_MB="${WEIGHT_CACHE_MB:-0}" WEIGHT_CACHE_FRAME_KB="${WEIGHT_CACHE_FRAME_KB:-256}" STATIC_COMPONENTS="${STATIC_COMPONENTS:-0}" BOARD="$BOARD" llvm )

if [ "${BUILD_USER_APPS:-0}" -eq 1 ]; then
    # Userspace C++ runtime + graphics library
    if [ ! -f ../../Libs/XEClib/libXEClib.a ] || [ "${FORCE_LIBS:-0}" -eq 1 ]; then
        ( cd ../../Libs/XEClib && make clean && make BLEED="${BLEED:-0}" llvm )
    fi
    # MAIBRA=1 rebuilds it too: the MaibraCapsule lives in the static library
    if [ ! -f ../../Libs/Chitralekha/libChitralekha.a ] || [ "${FORCE_LIBS:-0}" -eq 1 ] || [ "${MAIBRA:-0}" -eq 1 ]; then
        ( cd ../../Libs/Chitralekha && make clean && make BLEED="${BLEED:-0}" UNIKERNEL="${UNIKERNEL:-0}" llvm )
    fi
    # OpenGL ES 1.1 (Libs/GLES): small, always rebuilt with the apps that use it
    ( cd ../../Libs/GLES && make clean && make llvm )
    # Maibra user-space library (Libs/Maibra): MAIBRA=1 or MAIBRATEST=1
    if [ "${MAIBRA:-0}" -eq 1 ] || [ "${MAIBRATEST:-0}" -eq 1 ]; then
        ( cd ../../Libs/Maibra && make clean && make llvm )
    fi
    if [ "${NO_NETWORK:-0}" -eq 0 ]; then
        ( cd ../../Ports/zlib && make clean && make llvm )
        ( cd ../../Ports/brotli && make clean && make llvm )
        ( cd ../../Ports/mbedtls && make clean && make llvm )
    fi

    # The vendored input path owns 1AF4:1052 in the kernel; a user-space
    # input server would race it for the same PCI functions.
    if [ "${INPUTSRV:-0}" -eq 1 ] && [ "${BYPASS_VIRTIO_INPUT:-0}" -eq 1 ]; then
        echo "[llvm] inputsrv excluded: the vendored virtio-input path owns 1AF4:1052."
        INPUTSRV=0
    fi

    if [ -n "${USER_APPS:-}" ]; then
        IFS=', ' read -r -a APPS <<< "$USER_APPS"
        echo "[llvm] Building selected user apps only: ${APPS[*]}"
    else
        # All AArch64 user-space applications. Microkernel rule: --no-network
        # and --no-audio drop their whole userspace (daemons and tools) so a
        # removed component is never built, deployed, or packed. --axiss
        APPS=(
            Init DeodhaiXR Terminal Namdapha XELnch
            Calender Calculator Files Control XEShell btctl XENotes XEPaints XESheets
            Clipd dcltest Phulbari monitor Camera FontDemo GLScene VideoPlayer Screenshot
        )
        # hwtest unloads the in-kernel sound driver and claims its PCI function from
        # user space, so it is only built and packed when explicitly requested:
        #   HWTEST=1 ./Scripts/Linux/build_and_run_qemu.sh --llvm ...
        if [ "${HWTEST:-0}" -eq 1 ]; then
            APPS+=(hwtest)
        fi
        # sndsrv replaces the in-kernel sound driver with a user-space one; sndplay
        # plays a test tone through it. Both are opt-in:  SNDSRV=1 ./Scripts/...
        if [ "${SNDSRV:-0}" -eq 1 ]; then
            APPS+=(sndsrv sndplay svcmgr)
            if [ -n "${SVCTEST:-}" ]; then APPS+=(svcdummy); fi    # test-only short-lived service
        elif [ "${SNDPLAY:-0}" -eq 1 ]; then
            APPS+=(sndplay)       # tone test against the in-kernel driver
        fi
        # inputsrv replaces the kernel's virtio keyboard/tablet drivers with a user-space
        # one, supervised by svcmgr:  INPUTSRV=1 ./Scripts/Linux/build_and_run_qemu.sh ...
        if [ "${INPUTSRV:-0}" -eq 1 ]; then
            APPS+=(inputsrv)
            if [ "${SNDSRV:-0}" -ne 1 ]; then APPS+=(svcmgr); fi
        fi
        # generic IPC test: a daemons-group echo service and an ordinary-app client
        if [ "${IPCTEST:-0}" -eq 1 ]; then APPS+=(ipcsrv ipctest); fi
        # Maibra transfers (Docs/Development/Maibra.md): MAIBRA=1 packs the network
        # transport daemon, MAIBRATEST=1 also the headless test with a loopback peer
        if [ "${MAIBRA:-0}" -eq 1 ] || [ "${MAIBRATEST:-0}" -eq 1 ]; then APPS+=(maibrad Pathik); fi
        if [ "${MAIBRATEST:-0}" -eq 1 ]; then APPS+=(mbrtest); fi
        # AIPOOL=1: the "scan to chat" window for llmchat --serve (Pi --serve)
        if [ "${AIPOOL:-0}" -eq 1 ]; then APPS+=(AIPool); fi
        # native socket syscall conformance suite:  NETSYSTEST=1 ./Scripts/...
        if [ "${NETSYSTEST:-0}" -eq 1 ]; then APPS+=(netsystest); fi
        # user-space file system on /srv plus its two-user test:  SRVTEST=1
        if [ "${SRVTEST:-0}" -eq 1 ]; then
            APPS+=(fssrv srvtest)
            if [ "${SNDSRV:-0}" -ne 1 ] && [ "${INPUTSRV:-0}" -ne 1 ] && [ "${NETSRV:-0}" -ne 1 ]; then APPS+=(svcmgr); fi   # fssrv runs under the supervisor
        fi
        # netsrv replaces the kernel's virtio-net driver with a user-space one, supervised
        # by svcmgr; nettest pings the gateway every 2 s:  NETSRV=1 ./Scripts/...
        if [ "${NETTEST:-0}" -eq 1 ] && [ "${NETSRV:-0}" -ne 1 ]; then APPS+=(nettest); fi   # probe alone
        if [ "${NETSRV:-0}" -eq 1 ]; then
            APPS+=(netsrv nettest)
            if [ "${SNDSRV:-0}" -ne 1 ] && [ "${INPUTSRV:-0}" -ne 1 ]; then APPS+=(svcmgr); fi
        fi
        # gpusrv owns virtio-gpu from user space; the kernel component remains
        # available only as the supervisor's hand-back fallback.
        if [ "${GPUSRV:-0}" -eq 1 ]; then
            APPS+=(gpusrv svcmgr)
        fi
        if [ "${NO_AUDIO:-0}" -eq 0 ]; then
            APPS+=(DeodhaiAudio AudioPlayer Piano)
        else
            echo "[llvm] Audio userspace excluded (--no-audio)."
            rm -f ../../Resources/resources/deoaud.exe ../../Resources/resources/audplr.exe ../../Resources/resources/piano.exe
        fi
        if [ "${NO_NETWORK:-0}" -eq 0 ]; then
            APPS+=(ping udpecho route iptables NETMngr dig nslook Telnet Finger Gopher Ntpd http wifictl)
        else
            echo "[llvm] Network userspace excluded (--no-network)."
            rm -f ../../Resources/resources/ping.exe ../../Resources/resources/udpecho.exe \
                ../../Resources/resources/route.exe ../../Resources/resources/iptable.exe \
                ../../Resources/resources/netmngr.exe ../../Resources/resources/dig.exe \
                ../../Resources/resources/nslook.exe ../../Resources/resources/telnet.exe \
                ../../Resources/resources/finger.exe ../../Resources/resources/gopher.exe \
                ../../Resources/resources/ntpd.exe ../../Resources/resources/curl.exe \
                ../../Resources/resources/wifictl.exe \
                ../../Resources/resources/netsurf.exe
        fi
    fi
    for app in "${APPS[@]}"; do
        ( cd "../../Process/$app" && make clean && make BLEED="${BLEED:-0}" UNIKERNEL="${UNIKERNEL:-0}" DIRECT_SCANOUT="${DIRECT_SCANOUT:-0}" OPENXR="${OPENXR:-0}" llvm )
    done

    # Deploy the freshly built application binaries into the resources tree so
    # they get packed into initrd2.img by the caller's resource-copy step.
    [ -f ../../Process/Init/init.exe ]            && cp -f ../../Process/Init/init.exe            ../../Resources/resources/
    [ -f ../../Process/DeodhaiXR/deodxr.exe ]     && cp -f ../../Process/DeodhaiXR/deodxr.exe     ../../Resources/resources/
    [ -f ../../Process/Terminal/term.exe ]         && cp -f ../../Process/Terminal/term.exe         ../../Resources/resources/
    [ -f ../../Process/Namdapha/nmdapha.exe ]      && cp -f ../../Process/Namdapha/nmdapha.exe      ../../Resources/resources/
    [ -f ../../Process/XELnch/xelnch.exe ]         && cp -f ../../Process/XELnch/xelnch.exe         ../../Resources/resources/
    [ -f ../../Process/XEShell/xesh.exe ]          && cp -f ../../Process/XEShell/xesh.exe          ../../Resources/resources/
    if [ -z "${USER_APPS:-}" ]; then
        [ -f ../../Process/Calender/calendr.exe ]      && cp -f ../../Process/Calender/calendr.exe      ../../Resources/resources/
        [ -f ../../Process/Calculator/calc.exe ]       && cp -f ../../Process/Calculator/calc.exe       ../../Resources/resources/
        [ -f ../../Process/Phulbari/phlbari.exe ]     && cp -f ../../Process/Phulbari/phlbari.exe     ../../Resources/resources/
        [ -f ../../Process/Files/file.exe ]            && cp -f ../../Process/Files/file.exe            ../../Resources/resources/
        [ -f ../../Process/Control/ctrl.exe ]          && cp -f ../../Process/Control/ctrl.exe          ../../Resources/resources/
        [ -f ../../Process/btctl/btctl.exe ]           && cp -f ../../Process/btctl/btctl.exe           ../../Resources/resources/
        [ -f ../../Process/XENotes/xenotes.exe ]       && cp -f ../../Process/XENotes/xenotes.exe       ../../Resources/resources/
        [ -f ../../Process/Camera/camera.exe ]         && cp -f ../../Process/Camera/camera.exe         ../../Resources/resources/
        [ -f ../../Process/XEPaints/xepaints.exe ]     && cp -f ../../Process/XEPaints/xepaints.exe     ../../Resources/resources/
        [ -f ../../Process/XESheets/xesheets.exe ]     && cp -f ../../Process/XESheets/xesheets.exe     ../../Resources/resources/
        [ -f ../../Process/Clipd/clipd.exe ]           && cp -f ../../Process/Clipd/clipd.exe           ../../Resources/resources/
        [ -f ../../Process/dcltest/dcltest.exe ]       && cp -f ../../Process/dcltest/dcltest.exe       ../../Resources/resources/
    fi
    # Generic copy for any app passed via --apps
    for app in "${APPS[@]}"; do
        for exe in "../../Process/$app"/*.exe; do
            [ -f "$exe" ] && cp -f "$exe" ../../Resources/resources/
        done
    done
    if [ "${HWTEST:-0}" -eq 1 ]; then
        cp -f ../../Process/hwtest/hwtest.exe     ../../Resources/resources/
    else
        rm -f ../../Resources/resources/hwtest.exe
    fi
    if [ "${SNDSRV:-0}" -eq 1 ]; then
        cp -f ../../Process/sndsrv/sndsrv.exe     ../../Resources/resources/
        cp -f ../../Process/sndplay/sndplay.exe   ../../Resources/resources/
        cp -f ../../Process/svcmgr/svcmgr.exe     ../../Resources/resources/
    elif [ "${SNDPLAY:-0}" -eq 1 ]; then
        rm -f ../../Resources/resources/sndsrv.exe
        cp -f ../../Process/sndplay/sndplay.exe   ../../Resources/resources/
    else
        rm -f ../../Resources/resources/sndsrv.exe ../../Resources/resources/sndplay.exe
    fi
    # Service table for svcmgr (one service per line, see Process/svcmgr/main.cpp).
    # SVCTEST=restart|fallback|recover|selfcrash additionally builds the test hooks
    # into sndsrv/svcmgr, packs a short-lived dummy service and writes /svctest.cnf.
    RES=../../Resources/resources
    if [ "${NO_NETWORK:-0}" -eq 0 ]; then
        mkdir -p "$RES/etc/ssl/certs"
        cp -f ../../Ports/mbedtls/certs/cacert.pem "$RES/etc/ssl/certs/cacert.pem"
    else
        rm -rf "$RES/etc/ssl"
    fi
    if [ "${SNDSRV:-0}" -eq 1 ] || [ "${INPUTSRV:-0}" -eq 1 ] || [ "${NETSRV:-0}" -eq 1 ] || [ "${SRVTEST:-0}" -eq 1 ] || [ "${GPUSRV:-0}" -eq 1 ]; then
        cp -f ../../Process/svcmgr/svcmgr.exe "$RES/"
        {
            echo "# name path handback max_restarts window_s cooldown_s stable_s groups"
            if [ "${SNDSRV:-0}" -eq 1 ]; then echo "sndsrv /sndsrv.exe load_virtsnd 3 60 30 20 daemons"; fi
            if [ "${INPUTSRV:-0}" -eq 1 ]; then echo "inputsrv /inputsrv.exe load_virtio-kbd;load_virtio-tablet 3 60 30 20 daemons"; fi
            if [ "${SRVTEST:-0}" -eq 1 ]; then echo "fssrv /fssrv.exe - 3 60 2 4 daemons,world"; fi
            if [ "${NETSRV:-0}" -eq 1 ]; then echo "netsrv /netsrv.exe load_virtnet 3 60 30 20 daemons"; fi
            if [ "${GPUSRV:-0}" -eq 1 ]; then echo "gpusrv /gpusrv.exe load_virtgpu 3 60 30 20 daemons,world"; fi
            if [ -n "${SVCTEST:-}" ] && [ "${SNDSRV:-0}" -eq 1 ]; then echo "svcdummy /svcdummy.exe - 2 60 30 20 -"; fi
        } > "$RES/services.cnf"
        if [ -n "${SVCTEST:-}" ]; then
            printf '%s' "${SVCTEST}" > "$RES/svctest.cnf"
            if [ "${SNDSRV:-0}" -eq 1 ]; then cp -f ../../Process/svcdummy/svcdummy.exe "$RES/"; else rm -f "$RES/svcdummy.exe"; fi
        else
            rm -f "$RES/svctest.cnf" "$RES/svcdummy.exe"
        fi
        if [ "${INPUTSRV:-0}" -eq 1 ]; then cp -f ../../Process/inputsrv/inputsrv.exe "$RES/"; else rm -f "$RES/inputsrv.exe"; fi
        if [ "${NETSRV:-0}" -eq 1 ]; then
            cp -f ../../Process/netsrv/netsrv.exe "$RES/"
        else
            rm -f "$RES/netsrv.exe"
        fi
        if [ "${GPUSRV:-0}" -eq 1 ]; then
            cp -f ../../Process/gpusrv/gpusrv.exe "$RES/"
        else
            rm -f "$RES/gpusrv.exe"
        fi
    else
        rm -f "$RES/svcmgr.exe" "$RES/services.cnf" "$RES/svctest.cnf" "$RES/svcdummy.exe" "$RES/inputsrv.exe" "$RES/netsrv.exe" "$RES/gpusrv.exe"
    fi
    if [ "${SRVTEST:-0}" -eq 1 ]; then
        cp -f ../../Process/fssrv/fssrv.exe     "$RES/"
        cp -f ../../Process/srvtest/srvtest.exe "$RES/"
    else
        rm -f "$RES/fssrv.exe" "$RES/srvtest.exe"
    fi
    if [ "${IPCTEST:-0}" -eq 1 ]; then
        cp -f ../../Process/ipcsrv/ipcsrv.exe   "$RES/"
        cp -f ../../Process/ipctest/ipctest.exe "$RES/"
    else
        rm -f "$RES/ipcsrv.exe" "$RES/ipctest.exe"
    fi
    # Maibra: maibrad + /maibra.cnf. MAIBRA_PEER=<ipv4> adds that device as peer 1
    # (MAIBRA_PEER_NAME names it, MAIBRA_NAME names this one); MAIBRATEST=1
    # without a peer talks to itself over 127.0.0.1.
    if [ "${MAIBRA:-0}" -eq 1 ] || [ "${MAIBRATEST:-0}" -eq 1 ]; then
        cp -f ../../Process/maibrad/maibrad.exe "$RES/"
        {
            echo "# Maibra transport (Process/maibrad): name, port, peer <id> <ipv4> <port> <name>"
            echo "name ${MAIBRA_NAME:-$BOARD}"
            echo "port 47800"
            if [ -n "${MAIBRA_PEER:-}" ]; then
                echo "peer 1 ${MAIBRA_PEER} ${MAIBRA_PEER_PORT:-47800} ${MAIBRA_PEER_NAME:-peer}"
            elif [ "${MAIBRATEST:-0}" -eq 1 ]; then
                echo "peer 1 127.0.0.1 47800 loopback"
            fi
        } > "$RES/maibra.cnf"
    else
        rm -f "$RES/maibrad.exe" "$RES/maibra.cnf"
    fi
    # AIPOOL=1: Init starts llmchat --serve and the QR window from /aipool.cnf
    # (AIPOOL_NAME names this device on the chat page, AIPOOL_PORT its port)
    if [ "${AIPOOL:-0}" -eq 1 ]; then
        {
            echo "# Xeneva AI (llmchat --serve + Process/AIPool): device name, chat page port"
            echo "name ${AIPOOL_NAME:-$BOARD}"
            echo "port ${AIPOOL_PORT:-8080}"
            [ "${AIPOOL_ROLE:-}" != worker ] || echo "role worker"
            [ -z "${AIPOOL_RUN:-}" ] || echo "run ${AIPOOL_RUN}"
            [ -z "${AIPOOL_PEER:-}" ] || echo "peer ${AIPOOL_PEER}"
        } > "$RES/aipool.cnf"
    else
        rm -f "$RES/aipool.exe" "$RES/aipool.cnf"
    fi
    # the Calculator's "=" element block, read when "=" is dragged out
    [ -f ../../Process/Calculator/blocks/calceq.mbk ] && cp -f ../../Process/Calculator/blocks/calceq.mbk "$RES/"
    # Phulbari's frame element block, read when the film is dragged out
    [ -f ../../Process/Phulbari/blocks/pbframe.mbk ] && cp -f ../../Process/Phulbari/blocks/pbframe.mbk "$RES/"
    # Pathik, the traveller: his element block (app, desktop, other devices).
    # PATHIK_AWAY=1: this device's meadow starts empty (he lives on the other)
    [ -f ../../Process/Pathik/blocks/pathik.mbk ] && cp -f ../../Process/Pathik/blocks/pathik.mbk "$RES/"
    if [ "${PATHIK_AWAY:-0}" -eq 1 ]; then echo "away" > "$RES/pathik.cnf"; else rm -f "$RES/pathik.cnf"; fi
    # MAIBRADEMO: apps init opens one after another, each in front of the last.
    # 1 = xenotes,calc; phulbari = phulbari,xenotes; or a list, e.g.
    # MAIBRADEMO=phulbari,calc,xenotes (names: calc, xenotes, phulbari, ...)
    case "${MAIBRADEMO:-0}" in
        0|"") rm -f "$RES/mbrdemo.cnf" ;;
        1) echo "apps xenotes calc # Maibra demo (MAIBRADEMO)" > "$RES/mbrdemo.cnf" ;;
        phulbari) echo "apps phulbari xenotes # Maibra demo (MAIBRADEMO)" > "$RES/mbrdemo.cnf" ;;
        *) echo "apps ${MAIBRADEMO//,/ } # Maibra demo (MAIBRADEMO)" > "$RES/mbrdemo.cnf" ;;
    esac
    if [ "${MAIBRATEST:-0}" -eq 1 ]; then
        cp -f ../../Process/mbrtest/mbrtest.exe ../../Process/mbrtest/mbrrecv.exe "$RES/"
    else
        rm -f "$RES/mbrtest.exe" "$RES/mbrrecv.exe"
    fi
    if [ "${NETSYSTEST:-0}" -eq 1 ]; then
        cp -f ../../Process/netsystest/netsock.exe "$RES/"
    else
        rm -f "$RES/netsock.exe"
    fi
    if [ "${NETSRV:-0}" -eq 1 ] || [ "${NETTEST:-0}" -eq 1 ]; then
        cp -f ../../Process/nettest/nettest.exe "$RES/"
    else
        rm -f "$RES/nettest.exe"
    fi
    if [ -z "${USER_APPS:-}" ]; then
        if [ "${NO_AUDIO:-0}" -eq 0 ]; then
            cp -f ../../Process/DeodhaiAudio/deoaud.exe   ../../Resources/resources/
            cp -f ../../Process/AudioPlayer/audplr.exe    ../../Resources/resources/
        fi
        if [ "${NO_NETWORK:-0}" -eq 0 ]; then
            cp -f ../../Process/ping/ping.exe             ../../Resources/resources/
            cp -f ../../Process/udpecho/udpecho.exe       ../../Resources/resources/
            cp -f ../../Process/route/route.exe           ../../Resources/resources/
            cp -f ../../Process/iptables/iptable.exe      ../../Resources/resources/
            cp -f ../../Process/NETMngr/netmngr.exe       ../../Resources/resources/
            cp -f ../../Process/dig/dig.exe               ../../Resources/resources/
            cp -f ../../Process/nslook/nslook.exe         ../../Resources/resources/
            cp -f ../../Process/Telnet/telnet.exe         ../../Resources/resources/
            cp -f ../../Process/Finger/finger.exe         ../../Resources/resources/
            cp -f ../../Process/Gopher/gopher.exe         ../../Resources/resources/
            cp -f ../../Process/Ntpd/ntpd.exe             ../../Resources/resources/
            cp -f ../../Process/http/curl.exe             ../../Resources/resources/
            cp -f ../../Process/wifictl/wifictl.exe       ../../Resources/resources/
            if [ "${NO_NETSURF:-0}" -eq 0 ]; then
                ( cd ../../Ports/CssLibs && make llvm )
                ( cd ../../Process/NetSurf && make clean && make llvm )
                cp -f ../../Process/NetSurf/netsurf.exe   ../../Resources/resources/
            fi
        fi
    fi
fi

printf "${STY_GREEN}[llvm] AArch64 LLVM/Clang build complete.${STY_RST}\n"
