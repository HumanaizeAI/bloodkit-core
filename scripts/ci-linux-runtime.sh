#!/usr/bin/env bash
# Reproducible Linux runtime CI entrypoint for BloodKit.
# Runs root CI verification, builds the ABI 2 staticlib and standalone Go-free
# native host, verifies ELF shared-library linkage on Linux, and runs
# --self-check and --smoke.
set -euo pipefail

SKIP_CI=0
for arg in "$@"; do
    case "$arg" in
        --skip-ci)
            SKIP_CI=1
            ;;
        -h|--help)
            cat <<'USAGE'
Usage: scripts/ci-linux-runtime.sh [--skip-ci]

Options:
  --skip-ci   Skip running ./scripts/ci (useful when an earlier CI step already ran it).
USAGE
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

cd "$(dirname "$0")/.."

export BLOOD_JOBS="${BLOOD_JOBS:-2}"
if [[ -z "${BLOOD_CC:-}" ]]; then
    if command -v clang-16 >/dev/null 2>&1; then
        BLOOD_CC="$(command -v clang-16)"
    elif command -v clang >/dev/null 2>&1; then
        BLOOD_CC="$(command -v clang)"
    else
        echo "ERROR: neither clang-16 nor clang found in PATH" >&2
        exit 1
    fi
fi
export BLOOD_CC

echo "BLOOD_CC=${BLOOD_CC} BLOOD_JOBS=${BLOOD_JOBS}"

if [[ "$SKIP_CI" -eq 0 ]]; then
    ./scripts/ci
fi

mkdir -p dist

blood build bloodkit --offline --release --emit staticlib --emit-header dist/bloodkit.h -o dist/libbloodkit.a
if [[ ! -s dist/libbloodkit.a || ! -s dist/bloodkit.h ]]; then
    echo "ERROR: ABI 2 staticlib build outputs missing (dist/libbloodkit.a / dist/bloodkit.h)" >&2
    exit 1
fi

blood build bloodkit_runtime.main --offline --release -o dist/bloodkit-host
if [[ ! -x dist/bloodkit-host ]]; then
    echo "ERROR: standalone host binary missing or not executable: dist/bloodkit-host" >&2
    exit 1
fi

if [[ "$(uname -s)" == "Linux" ]]; then
    if ! command -v ldd >/dev/null 2>&1; then
        echo "ERROR: ldd not found on Linux" >&2
        exit 1
    fi
    ldd_output="$(ldd dist/bloodkit-host)"
    printf '%s\n' "$ldd_output"

    if printf '%s\n' "$ldd_output" | grep -qiE 'not found'; then
        echo "ERROR: dist/bloodkit-host has unresolved shared library dependencies" >&2
        exit 1
    fi
    if printf '%s\n' "$ldd_output" | grep -qiE 'libgo(\.so|[0-9-])|golang'; then
        echo "ERROR: dist/bloodkit-host unexpectedly links a Go runtime library" >&2
        exit 1
    fi
    for lib in libssl libcrypto libsrtp2 libjuice libusrsctp; do
        if ! printf '%s\n' "$ldd_output" | grep -qE "(^|[[:space:]])${lib}\.so"; then
            echo "ERROR: dist/bloodkit-host is missing expected native library: ${lib}" >&2
            exit 1
        fi
    done
else
    echo "Skipping Linux ldd verification on $(uname -s)"
fi

./dist/bloodkit-host --self-check
./dist/bloodkit-host --smoke
PYTHONDONTWRITEBYTECODE=1 python3 scripts/tests/test_host.py
