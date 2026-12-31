#!/usr/bin/env bash
# Reproducible, idempotent Linux native dependency installer for BloodKit
# (bloodkit ABI 2 staticlib + bloodkit_runtime Go-free RTC host).
# Supports Ubuntu 24.04 (noble) and Debian Bookworm (12).
set -euo pipefail

LIBJUICE_VERSION="1.7.7"
LIBJUICE_URL="https://github.com/paullouisageneau/libjuice/archive/refs/tags/v${LIBJUICE_VERSION}.tar.gz"
LIBJUICE_SHA256="dd14e73b6d308d9101e56c5cea7444f8b002621a28465faa5c14d09ae0c4351a"

NO_SUDO=0
for arg in "$@"; do
    case "$arg" in
        --no-sudo)
            NO_SUDO=1
            ;;
        -h|--help)
            cat <<'USAGE'
Usage: scripts/linux-deps.sh [--no-sudo]

Installs Linux build and native WebRTC transport dependencies for BloodKit
(OpenSSL, libsrtp2, libusrsctp, libopus, clang-16/clang, and pinned libjuice v1.7.7).

Options:
  --no-sudo   Do not invoke sudo even when not running as UID 0.
USAGE
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

SUDO=()
if [[ "$NO_SUDO" -eq 0 && "$(id -u)" -ne 0 ]]; then
    if command -v sudo >/dev/null 2>&1; then
        SUDO=(sudo)
    else
        echo "ERROR: must run as root, install sudo, or pass --no-sudo" >&2
        exit 1
    fi
fi

run_priv() {
    if [[ "${#SUDO[@]}" -gt 0 ]]; then
        "${SUDO[@]}" "$@"
    else
        "$@"
    fi
}

if ! command -v apt-get >/dev/null 2>&1; then
    echo "ERROR: apt-get is required (supported distros: Ubuntu 24.04, Debian Bookworm)" >&2
    exit 1
fi

run_priv env DEBIAN_FRONTEND=noninteractive apt-get update

# Debian Bookworm's default clang (14) fails Blood native tests; prefer clang-16
# when available (both Bookworm and Ubuntu 24.04 provide clang-16) and fall back
# to distro clang otherwise.
CLANG_PKG="clang"
if apt-cache show clang-16 >/dev/null 2>&1; then
    CLANG_PKG="clang-16"
fi

run_priv env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    ca-certificates \
    "$CLANG_PKG" \
    cmake \
    curl \
    libc6-dev \
    libcurl4-openssl-dev \
    libopus-dev \
    openssl \
    libssl-dev \
    libsrtp2-dev \
    libusrsctp-dev \
    zlib1g-dev \
    make \
    pkg-config

if command -v clang-16 >/dev/null 2>&1; then
    BLOOD_CC="$(command -v clang-16)"
elif command -v clang >/dev/null 2>&1; then
    BLOOD_CC="$(command -v clang)"
else
    echo "ERROR: neither clang-16 nor clang was found after installation" >&2
    exit 1
fi

has_libjuice() {
    if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libjuice; then
        return 0
    fi
    if [[ -e /usr/local/lib/libjuice.so && -f /usr/local/include/juice/juice.h ]]; then
        return 0
    fi
    return 1
}

if ! has_libjuice; then
    tmp_dir="$(mktemp -d)"
    trap 'rm -rf "$tmp_dir"' EXIT

    curl -fsSL --retry 2 "$LIBJUICE_URL" -o "$tmp_dir/libjuice.tgz"
    printf '%s  %s\n' "$LIBJUICE_SHA256" "$tmp_dir/libjuice.tgz" | sha256sum -c -

    tar -xzf "$tmp_dir/libjuice.tgz" -C "$tmp_dir"
    jobs="${BLOOD_JOBS:-$(nproc 2>/dev/null || echo 2)}"

    cmake -S "$tmp_dir/libjuice-${LIBJUICE_VERSION}" \
        -B "$tmp_dir/build" \
        -DCMAKE_C_COMPILER="$BLOOD_CC" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/usr/local \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DNO_TESTS=ON
    cmake --build "$tmp_dir/build" -j"$jobs"
    run_priv cmake --install "$tmp_dir/build"

    rm -rf "$tmp_dir"
    trap - EXIT
fi

LDCONFIG_BIN="$(command -v ldconfig || command -v /sbin/ldconfig || command -v /usr/sbin/ldconfig || true)"
if [[ -z "$LDCONFIG_BIN" ]]; then
    echo "ERROR: ldconfig not found" >&2
    exit 1
fi
run_priv "$LDCONFIG_BIN"

verify_header() {
    local hdr="$1"
    local dir
    for dir in /usr/local/include /usr/include; do
        if [[ -f "${dir}/${hdr}" ]]; then
            return 0
        fi
    done
    local match
    for match in /usr/include/*/"${hdr}"; do
        if [[ -f "$match" ]]; then
            return 0
        fi
    done
    echo "ERROR: required header not found: ${hdr}" >&2
    exit 1
}

for hdr in curl/curl.h openssl/ssl.h srtp2/srtp.h juice/juice.h usrsctp.h opus/opus.h; do
    verify_header "$hdr"
done

ldconfig_cache="$("$LDCONFIG_BIN" -p)"
for lib in libcurl libssl libcrypto libsrtp2 libjuice libusrsctp libopus; do
    if ! printf '%s\n' "$ldconfig_cache" | grep -E "(^|[[:space:]])${lib}\.so" >/dev/null; then
        echo "ERROR: required shared library not found in ldconfig cache: ${lib}" >&2
        exit 1
    fi
done

echo "Verified Linux native headers and libraries (OpenSSL, libsrtp2, libjuice ${LIBJUICE_VERSION}, libusrsctp, libopus)."
echo "BLOOD_CC=${BLOOD_CC}"
