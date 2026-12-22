#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
LOCK_FILE="$REPO_ROOT/config/dependencies/lwip.lock"
FREERDP_LOCK_FILE="$REPO_ROOT/config/dependencies/freerdp.lock"
SOURCES_FILE="$REPO_ROOT/bridge/vpn/lwip-sources.cmake"

# shellcheck disable=SC1090
source "$LOCK_FILE"
IOS_DEPLOYMENT_TARGET="$(sed -n 's/^IOS_DEPLOYMENT_TARGET=//p' "$FREERDP_LOCK_FILE")"
FREERDP_XCFRAMEWORK_NAME="$(sed -n 's/^XCFRAMEWORK_NAME=//p' "$FREERDP_LOCK_FILE")"

BUILD_ROOT="$REPO_ROOT/.build/vpn"
FREERDP_XCFRAMEWORK="$REPO_ROOT/artifacts/$FREERDP_XCFRAMEWORK_NAME"
OUTPUT_PATH="$REPO_ROOT/artifacts/$XCFRAMEWORK_NAME"
FETCH_ONLY=0

die() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

log() {
  printf '[vpn-build] %s\n' "$*"
}

usage() {
  sed -n 's/^#> //p' "$0"
}

#> Usage: scripts/build-vpn-xcframework.sh [options]
#>
#> Build the locked lwIP and the mr_vpn bridge (bridge/vpn: the in-app VPN's
#> engine, SOCKS5 server, OpenVPN and SoftEther clients) as a three-slice
#> static XCFramework. Like mRemoteSSH it carries no OpenSSL: it compiles
#> against the headers in FreeRDP.xcframework, whose OpenSSL the app links.
#>
#> Options:
#>   --fetch-only                Check out the locked lwIP and stop (for the
#>                               host tests in bridge/vpn).
#>   --freerdp-xcframework PATH  Use this generated FreeRDP XCFramework.
#>   --build-root PATH           Put sources and objects under PATH.
#>   --output PATH               Write the XCFramework to PATH.
#>   -h, --help                  Show this help.

while (($#)); do
  case "$1" in
    --fetch-only) FETCH_ONLY=1; shift ;;
    --freerdp-xcframework)
      (($# >= 2)) || die "--freerdp-xcframework requires a path"
      FREERDP_XCFRAMEWORK="$2"; shift 2 ;;
    --build-root)
      (($# >= 2)) || die "--build-root requires a path"
      BUILD_ROOT="$2"; shift 2 ;;
    --output)
      (($# >= 2)) || die "--output requires a path"
      OUTPUT_PATH="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option: $1" ;;
  esac
done

[[ "$LOCK_FORMAT_VERSION" == "1" ]] || die "unsupported lock format: $LOCK_FORMAT_VERSION"
[[ "$LWIP_COMMIT" =~ ^[0-9a-f]{40}$ ]] || die "invalid lwIP commit in lock"
[[ "$LWIP_LICENSE_SHA256" =~ ^[0-9a-f]{64}$ ]] || die "invalid lwIP license hash"
[[ "$IOS_DEPLOYMENT_TARGET" =~ ^[0-9]+([.][0-9]+)*$ ]] || die "invalid IOS_DEPLOYMENT_TARGET"

# ---- source ---------------------------------------------------------------

SOURCE_DIR="$BUILD_ROOT/src/lwip"
if [[ ! -d "$SOURCE_DIR/.git" ]]; then
  log "fetching lwIP $LWIP_COMMIT"
  mkdir -p "$SOURCE_DIR"
  git -C "$SOURCE_DIR" init -q
  git -C "$SOURCE_DIR" remote add origin "$LWIP_GIT_URL"
  git -C "$SOURCE_DIR" fetch -q --depth 1 origin "$LWIP_COMMIT"
fi
git -C "$SOURCE_DIR" checkout -q --detach "$LWIP_COMMIT"
[[ "$(git -C "$SOURCE_DIR" rev-parse HEAD)" == "$LWIP_COMMIT" ]] || die "lwIP checkout is not the locked commit"
[[ -z "$(git -C "$SOURCE_DIR" status --porcelain)" ]] || die "lwIP checkout has local changes: $SOURCE_DIR"
[[ "$(shasum -a 256 "$SOURCE_DIR/COPYING" | cut -d' ' -f1)" == "$LWIP_LICENSE_SHA256" ]] ||
  die "lwIP license changed; review it and update the lock"

if ((FETCH_ONLY)); then
  log "lwIP is at $SOURCE_DIR"
  exit 0
fi

# ---- build ----------------------------------------------------------------

export DEVELOPER_DIR="${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}"
for command_name in plutil shasum xcodebuild xcrun; do
  command -v "$command_name" >/dev/null 2>&1 || die "required command not found: $command_name"
done
[[ -x /usr/bin/libtool ]] || die "Apple /usr/bin/libtool is required"
[[ -f "$FREERDP_XCFRAMEWORK/Info.plist" ]] ||
  die "FreeRDP XCFramework not found (its OpenSSL is needed): $FREERDP_XCFRAMEWORK"
[[ ! -e "$OUTPUT_PATH" ]] || die "output already exists; choose a fresh --output path: $OUTPUT_PATH"

# The lists come from bridge/vpn/lwip-sources.cmake, shared with CMake.
list_of() {
  awk -v name="$1" '
    $0 ~ "^set\\(" name "$" { inside = 1; next }
    inside && /^\)/ { exit }
    inside { gsub(/^[ \t]+|[ \t]+$/, ""); print }
  ' "$SOURCES_FILE"
}
LWIP_SOURCES=()
while IFS= read -r line; do LWIP_SOURCES+=("${line/\$\{MR_LWIP_SOURCE_DIR\}/$SOURCE_DIR}"); done < <(list_of MR_LWIP_SOURCES)
VPN_SOURCES=()
while IFS= read -r line; do VPN_SOURCES+=("$REPO_ROOT/bridge/vpn/$line"); done < <(list_of MR_VPN_SOURCES)
VPN_DEFINES=()
for definition in $(sed -n 's/^set(MR_VPN_DEFINITIONS \(.*\))$/\1/p' "$SOURCES_FILE"); do VPN_DEFINES+=("-D$definition"); done
((${#LWIP_SOURCES[@]} > 20 && ${#VPN_SOURCES[@]} > 5)) || die "could not read the source lists from $SOURCES_FILE"

build_slice() {
  local slice="$1" identifier="$2" sdk="$3" target="$4"
  local slice_root="$BUILD_ROOT/obj/$slice"
  local headers="$FREERDP_XCFRAMEWORK/$identifier/Headers"
  local sdk_path objects=() source object

  [[ -f "$headers/openssl/evp.h" ]] || die "OpenSSL headers missing for $slice"
  rm -rf "$slice_root"
  mkdir -p "$slice_root"
  sdk_path="$(xcrun --sdk "$sdk" --show-sdk-path)"
  local common=(
    -target "$target" -isysroot "$sdk_path"
    -std=c11 -O2 -DNDEBUG -fno-common
    -ffile-prefix-map="$REPO_ROOT=/usr/src/mRemote"
    -ffile-prefix-map="$BUILD_ROOT=/usr/src/mRemote/.build/vpn"
    -isystem "$headers"
    -I "$REPO_ROOT/bridge/vpn/config" -I "$SOURCE_DIR/src/include"
  )
  for source in "${LWIP_SOURCES[@]}"; do
    object="$slice_root/lwip_$(basename "$(dirname "$source")")_$(basename "$source" .c).o"
    xcrun --sdk "$sdk" clang "${common[@]}" -w -c "$source" -o "$object"
    objects+=("$object")
  done
  for source in "${VPN_SOURCES[@]}"; do
    object="$slice_root/vpn_$(basename "$source" .c).o"
    xcrun --sdk "$sdk" clang "${common[@]}" "${VPN_DEFINES[@]}" \
      -Wall -Wextra -Werror -Wno-unused-parameter \
      -I "$REPO_ROOT/bridge/vpn/include" -I "$REPO_ROOT/bridge/vpn/src" \
      -c "$source" -o "$object"
    objects+=("$object")
  done

  /usr/bin/libtool -static -D -o "$slice_root/libmRemoteVPN.a" "${objects[@]}"
  [[ "$(xcrun lipo -archs "$slice_root/libmRemoteVPN.a")" == "arm64" ]] ||
    die "archive is not arm64 for $slice"
  if nm -g "$slice_root/libmRemoteVPN.a" 2>/dev/null | grep -q ' T _EVP_'; then
    die "the $slice archive defines OpenSSL symbols"
  fi
  # The loopback tunnel is for the host tests only.
  if nm -g "$slice_root/libmRemoteVPN.a" 2>/dev/null | grep -q ' T _mr_vpn_test_'; then
    die "the $slice archive carries test hooks"
  fi
}

log "building lwIP $LWIP_VERSION ($LWIP_COMMIT) and mr_vpn for iOS $IOS_DEPLOYMENT_TARGET"
build_slice device ios-arm64 iphoneos "arm64-apple-ios${IOS_DEPLOYMENT_TARGET}"
build_slice simulator ios-arm64-simulator iphonesimulator "arm64-apple-ios${IOS_DEPLOYMENT_TARGET}-simulator"
build_slice maccatalyst ios-arm64-maccatalyst macosx "arm64-apple-ios${IOS_DEPLOYMENT_TARGET}-macabi"

headers_root="$BUILD_ROOT/headers"
rm -rf "$headers_root"
mkdir -p "$headers_root"
cp -R "$REPO_ROOT/bridge/vpn/include/." "$headers_root/"

mkdir -p "$(dirname "$OUTPUT_PATH")"
xcodebuild -create-xcframework \
  -library "$BUILD_ROOT/obj/device/libmRemoteVPN.a" -headers "$headers_root" \
  -library "$BUILD_ROOT/obj/simulator/libmRemoteVPN.a" -headers "$headers_root" \
  -library "$BUILD_ROOT/obj/maccatalyst/libmRemoteVPN.a" -headers "$headers_root" \
  -output "$OUTPUT_PATH" >/dev/null

for forbidden in "$REPO_ROOT" '/Users/' '/private/tmp/' '/private/var/folders/'; do
  match="$(LC_ALL=C grep -R -a -F -l -- "$forbidden" "$OUTPUT_PATH" 2>/dev/null | head -n 1 || true)"
  [[ -z "$match" ]] || die "host path remains in the artifact: $forbidden ($match)"
done

checksum_file="$(dirname "$OUTPUT_PATH")/$(basename "$OUTPUT_PATH").sha256"
(
  cd "$(dirname "$OUTPUT_PATH")"
  find "$(basename "$OUTPUT_PATH")" -type f -print | LC_ALL=C sort |
    while IFS= read -r file_path; do shasum -a 256 "$file_path"; done
) > "$checksum_file"

log "build complete: $OUTPUT_PATH"
