#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_DIR="$ROOT/bin"
OBJ_DIR="$ROOT/build"
mkdir -p "$BIN_DIR" "$OBJ_DIR"

VERSION="$(tr -d '[:space:]' < "$ROOT/VERSION")"

audit_zero_dep() {
    local objdump="$1"
    local pe="$2"
    local leaf
    leaf="$(basename "$pe")"
    local dump dlls
    dump="$("$objdump" -p "$pe")"
    dlls="$(echo "$dump" | grep -i 'DLL Name:' | sed 's/^[[:space:]]*//' | tr '\n' ' ')"
    if echo "$dlls" | grep -Ei 'libgcc_s|libstdc\+\+|libwinpthread' >/dev/null; then
        echo "[FAIL] MinGW runtime DLL dependency leaked in $leaf!" >&2
        echo "  Imported DLLs: $dlls" >&2
        exit 1
    fi
    echo "  [Zero-Dep PASS] $leaf -> $dlls"
}

audit_xp_pe() {
    local objdump="$1"
    local pe="$2"
    local leaf
    leaf="$(basename "$pe")"
    local dump
    dump="$("$objdump" -p "$pe")"

    audit_zero_dep "$objdump" "$pe"

    local subsys
    subsys="$(echo "$dump" | grep -E 'MajorSubsystemVersion|MinorSubsystemVersion' | tr '\n' ' ')"
    echo "  [XP Subsys] $leaf -> $subsys"

    local forbidden='bcrypt\.dll|rstrtmgr\.dll|dwmapi\.dll|api-ms-win|RegGetValueW|RegDeleteTreeW|SetFileInformationByHandle|GetTickCount64|SHGetKnownFolderPath|inet_pton|inet_ntop|CopyFile2|FindFirstStreamW|GetDpiForWindow|InitOnceExecuteOnce|AcquireSRWLock|CancelIoEx'
    local leaks
    leaks="$(echo "$dump" | grep -E "$forbidden" || true)"
    if [[ -n "$leaks" ]]; then
        echo "[FAIL] XP PE import audit FAILED for $leaf! Forbidden Vista+ imports:" >&2
        echo "$leaks" >&2
        exit 1
    fi
    echo "  [XP Audit PASS] $leaf has ZERO Vista+ PE imports"
}

build_target() {
    local target="$1"
    local gxx windres objdump
    if [[ "$target" == "x64" ]]; then
        gxx="x86_64-w64-mingw32-g++-posix"
        windres="x86_64-w64-mingw32-windres"
        objdump="x86_64-w64-mingw32-objdump"
    else
        gxx="i686-w64-mingw32-g++-posix"
        windres="i686-w64-mingw32-windres"
        objdump="i686-w64-mingw32-objdump"
    fi

    echo "[StarCopy build] v$VERSION ($target) using $gxx"

    local is_xp=0
    local winver_flags=(-D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A00000D)
    if [[ "$target" == "xp" ]]; then
        is_xp=1
        winver_flags=(-DSTARCOPY_XP=1 -D_WIN32_WINNT=0x0501 -DNTDDI_VERSION=0x05010300)
    fi

    local common_flags=(
        -std=c++20 -O3 -Wall -Wextra -Wno-missing-field-initializers
        -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN
        -static -static-libgcc -static-libstdc++
        "${winver_flags[@]}"
    )
    local static_tail=(-Wl,-Bstatic -lstdc++ -lpthread -Wl,-Bdynamic)

    local res_obj="$OBJ_DIR/StarCopy_${target}.res"
    echo "  Compiling resources (StarCopy.rc -> $target)..."
    "$windres" -I "$ROOT/src/common" "$ROOT/src/common/StarCopy.rc" -O coff -o "$res_obj"

    local exe_name
    case "$target" in
        x64) exe_name="StarCopy.exe" ;;
        x86) exe_name="StarCopy-x86.exe" ;;
        xp)  exe_name="StarCopy-xp.exe" ;;
    esac
    local exe_out="$BIN_DIR/$exe_name"

    local engine_srcs=(
        "$ROOT/src/engine/main.cpp"
        "$ROOT/src/engine/topology.cpp"
        "$ROOT/src/engine/copy_engine.cpp"
        "$ROOT/src/engine/features.cpp"
        "$ROOT/src/engine/peer_net.cpp"
        "$ROOT/src/engine/mtp_device.cpp"
        "$ROOT/src/engine/trusted_installer.cpp"
        "$ROOT/src/engine/cli_shim.cpp"
        "$ROOT/src/engine/sys_replace.cpp"
        "$ROOT/src/engine/themes.cpp"
        "$ROOT/src/engine/ui_progress.cpp"
        "$ROOT/src/engine/explorer_hook.cpp"
        "$res_obj"
    )

    local exe_flags=("${common_flags[@]}")
    local libs
    if [[ "$is_xp" -eq 1 ]]; then
        engine_srcs+=("$ROOT/src/common/xp_shims.cpp")
        exe_flags+=(-Wl,--subsystem,console:5.01)
        libs=(-lole32 -loleaut32 -lshell32 -ladvapi32 -luuid -luser32 -lgdi32 -lpowrprof -lws2_32)
    else
        libs=(-lole32 -loleaut32 -lshell32 -ladvapi32 -luuid -luser32 -lgdi32 -lbcrypt -lrstrtmgr -lpowrprof -lws2_32)
        if "$gxx" -print-file-name=libportabledeviceguids.a | grep -q '/'; then
            libs+=(-lportabledeviceguids)
        fi
    fi

    echo "  Compiling $exe_name..."
    "$gxx" "${exe_flags[@]}" -municode "${engine_srcs[@]}" -o "$exe_out" "${libs[@]}" "${static_tail[@]}"

    if [[ "$is_xp" -eq 1 ]]; then
        audit_xp_pe "$objdump" "$exe_out"
        local xp_dll="$BIN_DIR/StarCopyXpHook.dll"
        echo "  Compiling StarCopyXpHook.dll..."
        "$gxx" "${common_flags[@]}" -Wl,--subsystem,windows:5.01 -shared \
            "$ROOT/src/shell/xp_hook_dllmain.cpp" \
            "$ROOT/src/shell/iat_hook.cpp" \
            "$ROOT/src/common/xp_shims.cpp" \
            "$ROOT/src/shell/StarCopyXpHook.def" \
            -o "$xp_dll" -lole32 -lshell32 -ladvapi32 -luuid -luser32 "${static_tail[@]}"
        audit_xp_pe "$objdump" "$xp_dll"
    else
        audit_zero_dep "$objdump" "$exe_out"
        local dll_name="StarCopyShell.dll"
        [[ "$target" == "x86" ]] && dll_name="StarCopyShell-x86.dll"
        local dll_out="$BIN_DIR/$dll_name"
        echo "  Compiling $dll_name..."
        "$gxx" "${common_flags[@]}" -shared \
            "$ROOT/src/shell/dllmain.cpp" \
            "$ROOT/src/shell/file_op_proxy.cpp" \
            "$ROOT/src/shell/drag_drop_ext.cpp" \
            "$ROOT/src/shell/iat_hook.cpp" \
            "$ROOT/src/shell/StarCopyShell.def" \
            -o "$dll_out" -lole32 -lshell32 -ladvapi32 -luuid -luser32 "${static_tail[@]}"
        audit_zero_dep "$objdump" "$dll_out"
    fi

    if [[ "$target" == "x64" ]]; then
        echo "  Compiling test_com_proxy.exe..."
        "$gxx" "${common_flags[@]}" -municode "$ROOT/bench/test_com_proxy.cpp" \
            -o "$BIN_DIR/test_com_proxy.exe" -lole32 -lshell32 -luuid "${static_tail[@]}"
    fi
}

TARGETS=("$@")
if [[ ${#TARGETS[@]} -eq 0 ]]; then
    TARGETS=(x64 x86 xp)
fi

for t in "${TARGETS[@]}"; do
    build_target "$t"
done

ls -lh "$BIN_DIR"/StarCopy*
echo "[StarCopy build] ALL TARGETS OK (v$VERSION)"
