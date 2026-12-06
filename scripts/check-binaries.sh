#!/bin/sh
# Checks the release binaries' properties:
#   scripts/check-binaries.sh windows build/windows/gizlet-card-windows-x64.exe
#     x86-64 PE that imports only DLLs Windows keeps in System32 (the C
#     runtime is msvcrt.dll or the UCRT's api-ms-win-crt-* API sets, which
#     the loader resolves to System32\ucrtbase.dll), so no libgcc or
#     winpthread DLL is needed and none can be planted beside it.
#   scripts/check-binaries.sh macos build/macos/gizlet-card-macos
#     arm64 + x86_64, macOS 14.0 or later, linking only libSystem.
set -eu
kind=$1 bin=$2
case $kind in
windows)
    objdump=$(command -v x86_64-w64-mingw32-objdump || command -v objdump)
    "$objdump" -f "$bin" | grep -q 'pei-x86-64' || { echo "$bin is not an x86-64 PE" >&2; exit 1; }
    dlls=$("$objdump" -p "$bin" | sed -n 's/^[[:space:]]*DLL Name: //p' | tr 'A-Z' 'a-z' | sort -u)
    bad=
    for d in $dlls; do
        case $d in
        kernel32.dll | msvcrt.dll | advapi32.dll | ntdll.dll | bcrypt.dll | api-ms-win-crt-*.dll) ;;
        *) bad="$bad $d" ;;
        esac
    done
    echo "$bin imports:" $dlls
    [ -z "$bad" ] || { echo "not from System32:$bad" >&2; exit 1; }
    ;;
macos)
    archs=$(lipo -archs "$bin")
    for a in arm64 x86_64; do
        case " $archs " in *" $a "*) ;; *) echo "$bin lacks $a ($archs)" >&2; exit 1 ;; esac
        minos=$(otool -l -arch "$a" "$bin" | awk '/LC_BUILD_VERSION/ { f = 1 } f && $1 == "minos" { print $2; exit }')
        [ "$minos" = 14.0 ] || { echo "$bin $a: minos $minos, not 14.0" >&2; exit 1; }
    done
    for a in arm64 x86_64; do
        for l in $(otool -L -arch "$a" "$bin" | tail -n +2 | awk '{ print $1 }'); do
            [ "$l" = /usr/lib/libSystem.B.dylib ] || { echo "$bin ($a) links $l" >&2; exit 1; }
        done
    done
    echo "$bin: $archs, macOS 14.0+, links only libSystem"
    ;;
*)
    echo "usage: $0 windows|macos BINARY" >&2
    exit 2
    ;;
esac
