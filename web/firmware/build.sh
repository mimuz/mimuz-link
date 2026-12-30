#!/bin/sh
#
#  build.sh mimuz-link web console: build the firmware offered by the firmware uploader
#
#  ©2026 by D.F.Mac.@TripArts Music
#  Programmed by Claude Code
#
#  ver. history
#
#  - 2026/11/22 : Start Writing
#  - 2026/11/22 : Version from the top package.json (checked against the firmware); run by "npm run build"
#  - 2026/11/22 : Record the source commit; quiet about the missing tag when run by release.sh
#  - 2026/11/23 : Also the basic client example (www/firmware/basic)
#  - 2026/12/23 : Radio as the first argument: espnow (www/firmware/<name>), talink (www/firmware/talink/<name>) or all
#  - 2026/12/30 : Keep the folder names of the build computer out of the firmware (and stop if any is left)
#
# Builds the bridge (examples/bridge/s3_bridge), the client test device (examples/client/c6_test_device, "client") and
# the basic client example (examples/client/basic, "basic") with arduino-cli and
# puts, for each, the bootloader, the partition table, boot_app0 and the application into www/firmware/<name>/ with
# a manifest.json for ESP Web Tools. The parts are written at the same offsets as "arduino-cli upload"; the merged
# image is not used because it covers the whole flash and would also overwrite the settings (NVS at 0x9000-0xDFFF:
# pairing, label, ...).
#
# The version comes from the top package.json (kept with the git tag v<version>; "npm version" changes both and
# copies it into the firmware sources). The build stops if the sources do not carry the same version, and warns if
# there are uncommitted changes or (except in a release, see release.sh, where the tag comes after the firmware
# commit) the commit is not the one tagged v<version>. Each manifest records the source commit ("rev").
#
# The radio is chosen at build time. espnow (the default) is built as before into www/firmware/<name>/. talink defines
# MIMUZ_LINK_TRANSPORT_TALINK, takes the ta-link library from the submodule third_party/ta-link (pinned to a tag) and
# writes www/firmware/talink/<name>/, with the ta-link LICENSE and NOTICE (Apache-2.0) next to it. Each manifest records
# the radio ("radio"), and for talink the ta-link version ("talink").
#
# usage: npm run build            (ESP-NOW; or web/firmware/build.sh [espnow|talink|all])
#        npm run build:talink     (ta-link)
# needs arduino-cli with the esp32 core, see the README
set -e

RADIO=${1:-espnow}
case "$RADIO" in
  espnow|talink) ;;
  all) sh "$0" espnow && exec sh "$0" talink ;;
  *) echo "usage: build.sh [espnow|talink|all]" >&2; exit 2 ;;
esac
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT="$ROOT/web/www/firmware"
TALINK="$ROOT/third_party/ta-link"
LIBS="--libraries $ROOT/libs --libraries $ROOT/test"
FLAGS=""
TLVER=""
SUFFIX=""
if [ "$RADIO" = talink ]; then
  if [ ! -f "$TALINK/arduino/ta_link/src/ta_link.h" ]; then
    echo "ta-link is missing; run: git submodule update --init" >&2
    exit 1
  fi
  OUT="$OUT/talink"
  LIBS="$LIBS --libraries $TALINK/arduino"
  FLAGS="-DMIMUZ_LINK_TRANSPORT_TALINK"
  TLVER=$(sed -n 's/^#define TL_LIB_VERSION "\(.*\)"/\1/p' "$TALINK/core/include/ta_link.h")
  SUFFIX=", ta-link"
  mkdir -p "$OUT"
  cp "$TALINK/LICENSE" "$OUT/LICENSE-ta-link.txt"
  cp "$TALINK/NOTICE" "$OUT/NOTICE-ta-link.txt"
fi
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

VERSION=$(node -e 'console.log(JSON.parse(require("fs").readFileSync(process.argv[1], "utf8")).version)' "$ROOT/package.json")
node "$ROOT/web/firmware/sync-version.mjs" --check || {
  echo "the version in the sources differs from package.json ($VERSION); run: node web/firmware/sync-version.mjs" >&2
  exit 1
}
REV=$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)
if [ -n "$(git -C "$ROOT" status --porcelain -- . ':!web/www/firmware' 2>/dev/null)" ] ||
   [ -n "$(git -C "$TALINK" status --porcelain 2>/dev/null)" ]; then
  REV="$REV-dirty"
  echo "warning: building with uncommitted changes ($REV); a release is built by: npm run release -- <version>" >&2
elif [ -z "$MIMUZ_RELEASE" ] && [ "$(git -C "$ROOT" describe --tags --exact-match 2>/dev/null)" != "v$VERSION" ]; then
  echo "warning: $REV is not the commit tagged v$VERSION (fine for testing; a release is built by: npm run release -- <version>)" >&2
fi
BUILT=$(date +%Y-%m-%dT%H:%M:%S%z)
DATA=$(arduino-cli config get directories.data)
# __FILE__ in the libraries and the core would put the folders of this computer, user name included, into the firmware.
# The last matching map wins, so the most general one comes first.
# (Needs "compile --clean": arduino-cli reuses a core compiled earlier even when these flags differ.)
FLAGS="$FLAGS \"-ffile-prefix-map=$HOME=home\" \"-ffile-prefix-map=$DATA=arduino\" \"-ffile-prefix-map=$ROOT=mimuz-link\""
CORE=$(ls -d "$DATA"/packages/esp32/hardware/esp32/*/ | sort -V | tail -1)
BOOT_APP0="$CORE/tools/partitions/boot_app0.bin"

# build <name> <title> <chip family> <fqbn> <sketch dir>
build() {
  name=$1 title=$2 chip=$3 fqbn=$4 sketch=$5
  [ -n "$SUFFIX" ] && title="${title%)}$SUFFIX)"  # e.g. "mimuz-link bridge (XIAO ESP32-S3, ta-link)"
  base=$(basename "$sketch")
  echo "== $name $RADIO ($fqbn)"
  # shellcheck disable=SC2086
  arduino-cli compile --clean $LIBS --fqbn "$fqbn" --build-property "compiler.cpp.extra_flags=$FLAGS" \
    --build-property "compiler.c.extra_flags=$FLAGS" --output-dir "$TMP/$name" "$ROOT/$sketch"
  for f in "$base.ino.bootloader.bin" "$base.ino.partitions.bin" "$base.ino.bin"; do
    if LC_ALL=C grep -aqF -e "$HOME" -e "$ROOT" "$TMP/$name/$f"; then
      echo "$f contains a folder name of this computer; not using it" >&2
      exit 1
    fi
  done
  rm -rf "${OUT:?}/$name"
  mkdir -p "$OUT/$name"
  cp "$TMP/$name/$base.ino.bootloader.bin" "$OUT/$name/bootloader.bin"
  cp "$TMP/$name/$base.ino.partitions.bin" "$OUT/$name/partitions.bin"
  cp "$BOOT_APP0" "$OUT/$name/boot_app0.bin"
  cp "$TMP/$name/$base.ino.bin" "$OUT/$name/app.bin"
  size=$(wc -c < "$OUT/$name/app.bin" | tr -d ' ')
  cat > "$OUT/$name/manifest.json" <<JSON
{
  "name": "$title",
  "version": "$VERSION",
  "radio": "$RADIO",$( [ -n "$TLVER" ] && printf '\n  "talink": "%s",' "$TLVER")
  "rev": "$REV",
  "built": "$BUILT",
  "app_size": $size,
  "new_install_prompt_erase": false,
  "new_install_improv_wait_time": 0,
  "builds": [
    {
      "chipFamily": "$chip",
      "parts": [
        { "path": "bootloader.bin", "offset": 0 },
        { "path": "partitions.bin", "offset": 32768 },
        { "path": "boot_app0.bin", "offset": 57344 },
        { "path": "app.bin", "offset": 65536 }
      ]
    }
  ]
}
JSON
  echo "   -> $OUT/$name (app $size bytes)"
}

build bridge "mimuz-link bridge (XIAO ESP32-S3)" "ESP32-S3" \
  "esp32:esp32:XIAO_ESP32S3:USBMode=default,CDCOnBoot=default" examples/bridge/s3_bridge
build client "mimuz-link client test device (XIAO ESP32-C6)" "ESP32-C6" \
  "esp32:esp32:XIAO_ESP32C6:CDCOnBoot=cdc,PartitionScheme=huge_app" examples/client/c6_test_device
build basic "mimuz-link client: basic example (XIAO ESP32-C6)" "ESP32-C6" \
  "esp32:esp32:XIAO_ESP32C6:CDCOnBoot=cdc,PartitionScheme=huge_app" examples/client/basic
echo "version $VERSION, radio $RADIO, rev $REV"
