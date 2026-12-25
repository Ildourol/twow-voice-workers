#!/usr/bin/env bash
# Fetch pinned third-party dependencies for twow-voice-workers.
# Idempotent: re-running verifies exact commits and skips completed work.
set -euo pipefail

WHISPER_URL="https://github.com/ggml-org/whisper.cpp.git"
WHISPER_SHA="c331e9ca30b539cb5104150cabd654b6d6cd011c"

MINIAUDIO_URL="https://github.com/mackron/miniaudio.git"
MINIAUDIO_SHA="877ea4a7c2601c7b0f2a44e83dfac42e6470fea6"

SHERPA_VERSION="v2.0.4"
SHERPA_RELEASE_BASE="https://github.com/k2-fsa/sherpa-onnx/releases/download/${SHERPA_VERSION}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

DEPS_DIR="${REPO_ROOT}/deps"
ARCH="auto"
SKIP_SHERPA=0
SKIP_WHISPER=0
SKIP_MINIAUDIO=0
TMP_EXTRACT=""

usage() {
    cat <<'EOF'
Usage: scripts/fetch-deps.sh [options]

Fetches pinned dependencies into <deps-dir> (default: <repo>/deps):
  whisper.cpp    <deps-dir>/whisper.cpp    @ c331e9ca30b539cb5104150cabd654b6d6cd011c
  miniaudio      <deps-dir>/miniaudio      @ 877ea4a7c2601c7b0f2a44e83dfac42e6470fea6
  sherpa-onnx    <deps-dir>/sherpa-static  (v2.0.4 static Linux prebuilt libs)

Options:
  --deps-dir <dir>       Dependency root directory (default: <repo>/deps)
  --arch <arch>          auto | aarch64 | x86_64 (default: auto)
  --skip-sherpa          Do not download/extract sherpa-onnx static libs
  --skip-whisper         Do not clone/update whisper.cpp
  --skip-miniaudio       Do not clone/update miniaudio
  -h, --help             Show this help
EOF
}

die() {
    echo "error: $*" >&2
    exit 1
}

cleanup() {
    if [ -n "${TMP_EXTRACT}" ] && [ -d "${TMP_EXTRACT}" ]; then
        rm -rf "${TMP_EXTRACT}"
    fi
}
trap cleanup EXIT

while [ $# -gt 0 ]; do
    case "$1" in
        --deps-dir)
            [ $# -ge 2 ] || die "--deps-dir requires a value"
            DEPS_DIR="$2"
            shift 2
            ;;
        --deps-dir=*)
            DEPS_DIR="${1#*=}"
            shift
            ;;
        --arch)
            [ $# -ge 2 ] || die "--arch requires a value"
            ARCH="$2"
            shift 2
            ;;
        --arch=*)
            ARCH="${1#*=}"
            shift
            ;;
        --skip-sherpa)
            SKIP_SHERPA=1
            shift
            ;;
        --skip-whisper)
            SKIP_WHISPER=1
            shift
            ;;
        --skip-miniaudio)
            SKIP_MINIAUDIO=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            usage >&2
            die "unknown option: $1"
            ;;
    esac
done

[ -n "${DEPS_DIR}" ] || die "--deps-dir must not be empty"

case "${ARCH}" in
    auto)
        machine="$(uname -m)"
        case "${machine}" in
            aarch64|arm64) ARCH="aarch64" ;;
            x86_64|amd64)  ARCH="x86_64" ;;
            *) die "unsupported machine architecture '${machine}'; pass --arch aarch64 or --arch x86_64" ;;
        esac
        ;;
    aarch64|x86_64)
        ;;
    *)
        die "unsupported --arch '${ARCH}' (expected auto, aarch64, or x86_64)"
        ;;
esac

command -v git >/dev/null 2>&1 || die "git is required"
command -v tar >/dev/null 2>&1 || die "tar is required"

mkdir -p "${DEPS_DIR}"
DEPS_DIR="$(cd "${DEPS_DIR}" && pwd)"

ensure_git_dep() {
    local name="$1"
    local url="$2"
    local sha="$3"
    local dir="$4"

    if [ ! -d "${dir}/.git" ]; then
        if [ -e "${dir}" ] && [ -n "$(ls -A "${dir}" 2>/dev/null || true)" ]; then
            die "${name}: '${dir}' exists but is not a git checkout; remove it and re-run"
        fi
        mkdir -p "${dir}"
        git -C "${dir}" init -q
    fi

    if git -C "${dir}" remote get-url origin >/dev/null 2>&1; then
        git -C "${dir}" remote set-url origin "${url}"
    else
        git -C "${dir}" remote add origin "${url}"
    fi

    local head=""
    head="$(git -C "${dir}" rev-parse --verify HEAD 2>/dev/null || true)"
    if [ "${head}" = "${sha}" ] \
        && git -C "${dir}" diff --quiet 2>/dev/null \
        && git -C "${dir}" diff --cached --quiet 2>/dev/null; then
        echo "[fetch-deps] ${name}: already at ${sha}"
        return 0
    fi

    echo "[fetch-deps] ${name}: checking out ${sha}"
    if ! git -C "${dir}" fetch --depth 1 origin "${sha}"; then
        git -C "${dir}" fetch origin || die "${name}: failed to fetch ${sha} from ${url}"
    fi
    git -C "${dir}" checkout --force --detach "${sha}" \
        || die "${name}: failed to check out ${sha}"

    head="$(git -C "${dir}" rev-parse --verify HEAD 2>/dev/null || true)"
    [ "${head}" = "${sha}" ] || die "${name}: HEAD is '${head}', expected '${sha}'"
    echo "[fetch-deps] ${name}: ready at ${sha}"
}

download_file() {
    local url="$1"
    local out="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fL --retry 3 --retry-delay 2 --connect-timeout 20 -o "${out}" "${url}"
    elif command -v wget >/dev/null 2>&1; then
        wget -t 3 -O "${out}" "${url}"
    else
        die "curl or wget is required to download ${url}"
    fi
}

fetch_sherpa() {
    local platform=""
    case "${ARCH}" in
        aarch64) platform="aarch64" ;;
        x86_64)  platform="x64" ;;
        *) die "internal error: unhandled arch '${ARCH}'" ;;
    esac

    local archive_name="sherpa-onnx-${SHERPA_VERSION}-linux-${platform}-static-lib.tar.bz2"
    local url="${SHERPA_RELEASE_BASE}/${archive_name}"
    local dest="${DEPS_DIR}/sherpa-static"
    local cache_dir="${DEPS_DIR}/.cache"
    local archive="${cache_dir}/${archive_name}"
    local marker="${dest}/.twow-sherpa-arch"

    if [ -f "${marker}" ] && [ "$(cat "${marker}" 2>/dev/null || true)" = "${ARCH}" ] \
        && [ -d "${dest}" ] \
        && [ -n "$(find "${dest}" -type f -name '*.a' -print -quit)" ]; then
        echo "[fetch-deps] sherpa-onnx ${SHERPA_VERSION} (${ARCH}): already extracted at ${dest}"
        return 0
    fi

    mkdir -p "${cache_dir}"

    if [ -s "${archive}" ] && ! tar -tjf "${archive}" >/dev/null 2>&1; then
        echo "[fetch-deps] sherpa-onnx: cached archive is invalid, re-downloading" >&2
        rm -f "${archive}"
    fi

    if [ ! -s "${archive}" ]; then
        echo "[fetch-deps] sherpa-onnx ${SHERPA_VERSION} (${ARCH}): downloading ${url}"
        local part="${archive}.part"
        rm -f "${part}"
        download_file "${url}" "${part}" || die "failed to download ${url}"
        mv -f "${part}" "${archive}"
    else
        echo "[fetch-deps] sherpa-onnx ${SHERPA_VERSION} (${ARCH}): using cached ${archive}"
    fi

    tar -tjf "${archive}" >/dev/null 2>&1 || die "invalid tar.bz2 archive: ${archive}"

    # Detect an optional single top-level wrapper directory.
    local strip=0
    local first=""
    local entry="" norm="" top=""
    while IFS= read -r entry; do
        norm="${entry#./}"
        norm="${norm#/}"
        [ -n "${norm}" ] || continue
        if [[ "${norm}" != */* ]]; then
            first="__NO_WRAPPER__"
            break
        fi
        top="${norm%%/*}"
        if [ -z "${first}" ]; then
            first="${top}"
        elif [ "${top}" != "${first}" ]; then
            first="__NO_WRAPPER__"
            break
        fi
    done < <(tar -tjf "${archive}")

    if [ -n "${first}" ] && [ "${first}" != "__NO_WRAPPER__" ]; then
        local common=1
        while IFS= read -r entry; do
            norm="${entry#./}"
            norm="${norm#/}"
            [ -n "${norm}" ] || continue
            if [[ "${norm}" != "${first}/"* ]]; then
                common=0
                break
            fi
        done < <(tar -tjf "${archive}")
        if [ "${common}" -eq 1 ]; then
            strip=1
        fi
    fi

    TMP_EXTRACT="$(mktemp -d "${DEPS_DIR}/.sherpa-extract.XXXXXX")"
    tar -xjf "${archive}" -C "${TMP_EXTRACT}" --strip-components="${strip}"

    if [ -z "$(find "${TMP_EXTRACT}" -type f -name '*.a' -print -quit)" ]; then
        die "sherpa-onnx archive extracted without any static .a archives: ${archive}"
    fi

    rm -rf "${dest}"
    mv "${TMP_EXTRACT}" "${dest}"
    TMP_EXTRACT=""

    # Normalize layout so CMake always finds include/sherpa-onnx/c-api/c-api.h and lib/*.a.
    if [ ! -d "${dest}/lib" ] && [ -n "$(find "${dest}" -maxdepth 1 -type f -name '*.a' -print -quit)" ]; then
        mkdir -p "${dest}/lib"
        find "${dest}" -maxdepth 1 -type f -name '*.a' -exec mv -t "${dest}/lib" {} +
    fi
    if [ ! -f "${dest}/include/sherpa-onnx/c-api/c-api.h" ]; then
        mkdir -p "${dest}/include/sherpa-onnx/c-api"
        if [ -f "${dest}/c-api.h" ]; then
            cp -f "${dest}/c-api.h" "${dest}/include/sherpa-onnx/c-api/c-api.h"
        else
            local capi_url="https://raw.githubusercontent.com/k2-fsa/sherpa-onnx/5e66ba3db9e93f1b76a7ae748f15e343ecbb6786/sherpa-onnx/c-api/c-api.h"
            echo "[fetch-deps] sherpa-onnx: fetching pinned c-api.h from ${capi_url}"
            download_file "${capi_url}" "${dest}/include/sherpa-onnx/c-api/c-api.h" \
                || die "failed to download pinned sherpa-onnx c-api.h"
        fi
    fi

    printf '%s\n' "${ARCH}" > "${marker}"
    echo "[fetch-deps] sherpa-onnx ${SHERPA_VERSION} (${ARCH}): extracted to ${dest}"
    ls -la "${dest}"
    ls -la "${dest}/lib" 2>/dev/null || true
}

echo "[fetch-deps] deps dir: ${DEPS_DIR}"
echo "[fetch-deps] arch:     ${ARCH}"

if [ "${SKIP_WHISPER}" -eq 0 ]; then
    ensure_git_dep "whisper.cpp" "${WHISPER_URL}" "${WHISPER_SHA}" "${DEPS_DIR}/whisper.cpp"
fi

if [ "${SKIP_MINIAUDIO}" -eq 0 ]; then
    ensure_git_dep "miniaudio" "${MINIAUDIO_URL}" "${MINIAUDIO_SHA}" "${DEPS_DIR}/miniaudio"
fi

if [ "${SKIP_SHERPA}" -eq 0 ]; then
    fetch_sherpa
fi

echo "[fetch-deps] done"
