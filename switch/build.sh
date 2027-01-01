#!/bin/bash
# Builds the Switch NRO in WSL (as root).
#   sources $TMNT_ROOT/src (rsync'd here from the git checkout), SDK $TMNT_ROOT/rexglue-sdk (ReXGlue v0.10.0
#   + patches/rexglue-sdk common and .linux patches, committed there, + switch/sdk-edits.py + sdk-edits-tmnt.py),
#   host CLI built from that SDK (out/linux-amd64/Release/rexglue), the game's files in
#   $TMNT_ROOT/src/game/extracted (never committed), NVK /root/cbfd/nvk-sdk-real/lib/libvulkan.a, devkitPro /opt/devkitpro.
#   switch/build.sh [ninja targets...]
# Every run reconfigures with the version from git ("0.<commit count>.<sha7>", the NACP's display
# version, hbmenu shows it) and writes tmnt_version.h (the same string + the build time, the first
# log line), so a log and an NRO can always be matched to a commit.
set -eu
ROOT=${TMNT_ROOT:-/root/tmntu}
SRC=$ROOT/src
SDK=${REXSDK_DIR:-$ROOT/rexglue-sdk}
NVK_SDK=${NVK_SDK:-/root/cbfd/nvk-sdk-real}
GIT_DIR=${TMNT_GIT_DIR:-$(cd "$(dirname "$0")/.." && pwd)}
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
# No Windows folders in PATH: CMake derives its library search from it, and each lookup under /mnt goes over 9p
# (2026-12-24: 5 minutes for one configure on a busy PC).
PATH=$(printf %s "$PATH" | tr : '\n' | awk '!/^\/mnt\//' | paste -sd:)
export PATH=$DEVKITPRO/tools/bin:$DEVKITPRO/devkitA64/bin:$PATH
# TMNT_LTO=ON: link-time optimisation (switch/switch.cmake TMNT_SWITCH_LTO), in its own build folder; the log's name
# ends in "-lto". No old builds are kept: deploy.sh keeps the ELF of the version on the console, git has the rest.
LTO=${TMNT_LTO:-OFF}; LTO=${LTO^^}
FLAVOUR=$([ "$LTO" = ON ] && echo "-lto" || true)
BUILD=${TMNT_BUILD_DIR:-$SRC/out/build/switch$FLAVOUR}
# TMNT_PGO=gen | use: a build that counts branches | one that uses the counts in $ROOT/gcda (switch/switch.cmake TMNT_PGO).
PGO=${TMNT_PGO:-}
if [ -n "$PGO" ]; then BUILD=${TMNT_BUILD_DIR:-$SRC/out/build/switch-pgo}; FLAVOUR=-pgo$PGO; fi
[ "$PGO" != use ] || ls "$ROOT"/gcda/*.gcda > /dev/null || { echo "no profile in $ROOT/gcda"; exit 1; }
MANIFEST=tmnt_turtles_in_time_reshelled_manifest.toml
# The base port's codegen tools: loop_barriers.py (guest loads are not volatile, see sdk-edits-tmnt.py).
BASE_TOOLS=${TMNT_BASE_TOOLS:-/mnt/d/git/dev/renut-ref/renut_nx_ultimate_base/tools}

[ -f "$NVK_SDK/lib/libvulkan.a" ] || { echo "no NVK: $NVK_SDK/lib/libvulkan.a (cbfd-switch switch/build-nvk.sh)"; exit 1; }
CLI=$SDK/out/linux-amd64/Release/rexglue
[ -x "$CLI" ] || { echo "no host CLI: $CLI"; exit 1; }

mkdir -p "$SRC"
rsync -rlc --delete --exclude /out --exclude /game --exclude /generated --exclude /.git --exclude /graphify-out "$GIT_DIR/" "$SRC/"
[ -f "$SRC/game/extracted/default.xex" ] || { echo "no game files: $SRC/game/extracted/default.xex"; exit 1; }
# Switch only: skip_msr (the SDK's one process-wide mtmsrd mutex cost the Castlevania port a third of its
# worker time) and the condition, count, carry and reservation registers as C++ locals (0.118; +15 % in the Castlevania
# port). The flags go into the copy's [entrypoint] and [[modules]] (TMNT_r had none, not even skip_msr, until 0.117); the
# PC manifest stays as it is.
sed -i -E '/^(\[entrypoint\]|\[\[modules\]\])\r?$/a skip_msr = true\ncr_as_local = true\nctr_as_local = true\nxer_as_local = true\nreserved_as_local = true' "$SRC/$MANIFEST"
# The edits go onto a clean SDK whenever they changed: a newer sdk-edits.py on an SDK that holds an older
# one's inserts keeps stale code (hcu-switch 0.106: the game hung after its intro). The SDK's HEAD is the
# commit with patches/rexglue-sdk applied.
EDITS_STAMP=$(cat "$SRC/switch/sdk-edits.py" "$SRC/switch/sdk-edits-tmnt.py" | sha1sum | cut -c1-40)
if [ "$(cat "$SDK/.tmnt-edits-stamp" 2>/dev/null)" != "$EDITS_STAMP" ]; then
    echo "sdk edits changed: resetting $SDK to $(git -C "$SDK" rev-parse --short HEAD)"
    git -C "$SDK" checkout -q -- . && git -C "$SDK" clean -fdq -e /out
    git -C "$SDK" submodule foreach -q 'git checkout -q -- . && git clean -fdq'
    rm -f "$SDK/.tmnt-edits-stamp"
fi
python3 "$SRC/switch/sdk-edits.py" "$SDK"
# A second pass: some sdk-edits.py inserts anchor on text an earlier insert of the same run writes.
python3 "$SRC/switch/sdk-edits.py" "$SDK" > /dev/null
python3 "$SRC/switch/sdk-edits-tmnt.py" "$SDK"
echo "$EDITS_STAMP" > "$SDK/.tmnt-edits-stamp"
# The CLI embeds the codegen templates: rebuild it after the SDK edits, and regenerate when the manifest,
# its config includes or the codegen sources changed.
cmake --build "$SDK/out/build/linux-amd64" --config Release --target rexglue > "$ROOT/cli-build.log" 2>&1 || { tail -20 "$ROOT/cli-build.log"; exit 1; }
CG_STAMP=$(cat "$BASE_TOOLS/loop_barriers.py" "$SRC/$MANIFEST" "$SRC"/config/*.toml "$SDK/resources/templates/codegen/pch_h.inja" $(find "$SDK/src/codegen" "$SDK/include/rex/codegen" -type f | sort) | sha1sum | cut -c1-40)
if [ ! -f "$SRC/generated/default/sources.cmake" ] || [ "$(cat "$SRC/generated/.tmnt-codegen-stamp" 2>/dev/null)" != "$CG_STAMP" ]; then
    (cd "$SRC" && "$CLI" codegen --ignore-stamp $MANIFEST > "$ROOT/codegen.log" 2>&1) || { tail -20 "$ROOT/codegen.log"; exit 1; }
    python3 "$BASE_TOOLS/loop_barriers.py" "$SRC/generated/default" "$SRC/generated/tmnt_r"
    echo "$CG_STAMP" > "$SRC/generated/.tmnt-codegen-stamp"
fi
# The codegen drops the game's own cache hints (PhysX, D3D): give them back, a 128-byte line of the 360 is two here. Same line
# and no branch, so a recorded profile stays valid. An r0 in the first place means 0.
HINTS=$(awk '/^\t\/\/ dcbt(st)? r/{print FILENAME; nextfile}' "$SRC"/generated/{default,tmnt_r}/*.cpp)
[ -z "$HINTS" ] || sed -i -E -e '/^\t\/\/ dcbt(st)? r/{s/ r0,/ 0,/; s/r([0-9]+)/ctx.r\1.u32/g;
    s/^\t\/\/ dcbt(st)? ([^,]+),([^ ]+) *$/\t{ const uint8_t* line = REX_RAW_ADDR((\2 + \3) \& ~127u); __builtin_prefetch(line, W\1); __builtin_prefetch(line + 64, W\1); }/; s/Wst/1/g; s/W\)/0)/g}' $HINTS

COUNT=$(git -c safe.directory="*" -C "$GIT_DIR" rev-list --count HEAD 2>/dev/null || echo 0)
SHA=$(git -c safe.directory="*" -C "$GIT_DIR" rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
DIRTY=$(git -c safe.directory="*" -c core.autocrlf=true -C "$GIT_DIR" status --porcelain --untracked-files=no 2>/dev/null | grep -q . && echo "+" || true)
VERSION="0.$COUNT.$SHA$DIRTY"
STAMP=$(date -u +%Y-%m-%dT%H:%MZ)
# The build id names the log (tmnt_log_<id>.txt): two builds of one commit do not write over each other's log.
BUILD_ID="$VERSION-${STAMP//[-:]/}$FLAVOUR"
mkdir -p "$BUILD"
printf '#define TMNT_VERSION "%s"\n#define TMNT_BUILD_UTC "%s"\n#define TMNT_BUILD_ID "%s"\n' "$VERSION" "$STAMP" "$BUILD_ID" > "$BUILD/tmnt_version.h.new"
if ! cmp -s "$BUILD/tmnt_version.h.new" "$BUILD/tmnt_version.h" 2>/dev/null; then
    mv "$BUILD/tmnt_version.h.new" "$BUILD/tmnt_version.h"
else
    rm -f "$BUILD/tmnt_version.h.new"
fi
echo "version $VERSION, built $STAMP"
# NRO icon from the player's game files (banner.png, title_icon.png), game art kept outside git.
ICON=$ROOT/icon/tmnt_icon_256.jpg
mkdir -p "$ROOT/icon"
python3 "$SRC/tools/game_icon.py" "$SRC/game/extracted" "$ICON" || rm -f "$ICON"

# deko3d renderer shaders (shared with cvhd-recomp): the present shaders and the game's shaders as DKSH. They go
# into the NRO (romfs:/shaders/, nx_create_nro ROMFS in switch/switch.cmake), so the NRO is the whole deploy and
# can not run with another build's shaders (console 0.84 ran with the card's 0.78 folder). The game's shaders come
# from the trace backend's --dump_shaders directory ($TMNT_SHADER_DUMPS) through tools/xenos2glsl.py + uam.
# The shader compiler: renut's patched uam 1.1.0 (TMNT_UAM_SRC, built once into $ROOT/uam-build), 6 % fewer
# pixel shader instructions than devkitPro's uam on the game's shaders. TMNT_UAM=/opt/devkitpro/tools/bin/uam: the stock one.
UAM_SRC=${TMNT_UAM_SRC:-$SRC/third_party/uam}  # the same sources the game links (BuildShader)
if [ -z "${TMNT_UAM:-}" ]; then
    if [ ! -x "$ROOT/uam-build/uam" ]; then
        cmake -S "$UAM_SRC" -B "$ROOT/uam-build" -G Ninja -DCMAKE_BUILD_TYPE=Release > "$ROOT/uam-build.log" 2>&1 &&
            cmake --build "$ROOT/uam-build" --target uam_tool >> "$ROOT/uam-build.log" 2>&1 ||
            { tail -20 "$ROOT/uam-build.log"; exit 1; }
    fi
    TMNT_UAM=$ROOT/uam-build/uam
fi
export UAM=$TMNT_UAM
echo "uam: $UAM"
ROMFS=$BUILD/romfs
rm -rf "$ROMFS"
mkdir -p "$ROMFS/shaders"
for s in vert frag; do
    "$UAM" -s $s -o "$ROMFS/shaders/present.$s.dksh" "$SRC/src/gpu/shaders/present.$s"
done
"$UAM" -s frag -o "$ROMFS/shaders/depthcopy.frag.dksh" "$SRC/src/gpu/shaders/depthcopy.frag"
"$UAM" -s frag -o "$ROMFS/shaders/depthrestore.frag.dksh" "$SRC/src/gpu/shaders/depthrestore.frag"
"$UAM" -s frag -o "$ROMFS/shaders/lights.frag.dksh" "$SRC/src/gpu/shaders/lights.frag"
SHADER_DUMPS=${TMNT_SHADER_DUMPS:-$ROOT/shaders_trace}
if [ -d "$SHADER_DUMPS" ]; then
    rm -rf "$BUILD/glsl"
    # A shader that is silently missing from the NRO is a draw that the game skips: any FAIL line stops the build.
    python3 "$SRC/tools/xenos2glsl.py" --all "$SHADER_DUMPS" --out-dir "$BUILD/glsl" --check > "$BUILD/xenos2glsl.log"
    tail -1 "$BUILD/xenos2glsl.log"
    if grep '^FAIL' "$BUILD/xenos2glsl.log"; then echo "shader translation failed: $BUILD/xenos2glsl.log"; exit 1; fi
    for f in "$BUILD"/glsl/*.glsl.dksh; do
        [ -f "$f" ] || continue
        cp "$f" "$ROMFS/shaders/$(basename "$f" .glsl.dksh).dksh"
    done
    # The instancing vertex shaders (computed fetch indices): the index bias and the per-instance streams, one
    # line each, for the backend.
    for f in "$BUILD"/glsl/*.vert.inst; do
        [ -f "$f" ] && cp "$f" "$ROMFS/shaders/"
    done
    # The pixel shaders that read the texture sizes from the TexSize buffer (xenos2glsl tex_size): one marker each.
    for f in "$BUILD"/glsl/*.frag.tsize; do
        [ -f "$f" ] && cp "$f" "$ROMFS/shaders/"
    done
    # The pixel shaders with bool-constant variants (xenos2glsl BOOL_VARIANTS): their bool values.
    for f in "$BUILD"/glsl/*.frag.bools; do
        [ -f "$f" ] && cp "$f" "$ROMFS/shaders/"
    done
fi

cmake -S "$SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DREXSDK_DIR="$SDK" -DREXGLUE_HOST_CLI=/bin/true -DNVK_SDK="$NVK_SDK" -DTMNT_VERSION="$VERSION" -DTMNT_ICON="$ICON" \
    -DTMNT_DEKO3D_LIB="${TMNT_DEKO3D_LIB:-deko3d}" -DTMNT_SWITCH_LTO="$LTO" -DTMNT_KEEP_VOLATILE="${TMNT_KEEP_VOLATILE:-OFF}" \
    -DTMNT_PGO="$PGO" -DTMNT_PGO_DIR="$ROOT/gcda" \
    -DREXGLUE_ENABLE_TRACY=OFF -DREXGLUE_ENABLE_PERF_COUNTERS=ON > "$BUILD/configure.log" 2>&1 \
    || { tail -20 "$BUILD/configure.log"; exit 1; }
# A failed build must not leave the previous NRO behind for deploy.sh.
rm -f "$BUILD/tmnt.nro"
cmake --build "$BUILD" --parallel "${TMNT_JOBS:-12}" ${1:+--target "$@"}
# The build's own codegen step would write the files again without the loop barriers (and with a stale CLI in the CMake
# cache without the SDK edits: 0.120), so it gets /bin/true above: only the codegen of this script counts.
for h in "$SRC"/generated/*/*_pch.h; do
    grep -q 'define REX_NX_STACK' "$h" || { echo "no SDK edits in $h"; rm -f "$BUILD/tmnt.nro"; exit 1; }
    cat "$(dirname "$h")"/*_recomp.*.cpp | grep -q 'REX_LOOP_BARRIER();' ||
        { echo "no loop barriers next to $h"; rm -f "$BUILD/tmnt.nro"; exit 1; }
done
# ld --section-ordering-file puts its functions in front of everything: the NRO must still begin with _start.
[ ! -f "$BUILD/tmnt.nro" ] || "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-nm" "$BUILD/tmnt.elf" | awk '$1 ~ /^0+$/ && $3 == "_start" {f=1} END {exit !f}' ||
    { echo "_start is not the first code of tmnt.elf"; rm -f "$BUILD/tmnt.nro"; exit 1; }
# 2 MB or more of cold code in front of the hot functions and behind them (switch/host/code_blocks_nx.cpp).
[ ! -f "$BUILD/tmnt.nro" ] || { sed -n 's/^ *\/\* \(hot\|cold\) \*\/.*/= \1/p; s/^ *\*(\.text\.\(.*\)).*/\1/p' "$SRC/switch/hot_functions.ld"
    echo "= nm"; "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-nm" "$BUILD/tmnt.elf"; } | awk '
    $1 == "=" {part = $2; next} part == "hot" {hot[$1] = 1; next} part != "nm" {next}
    {a = strtonum("0x" $1)} $3 in hot {at[++n] = a} $3 == "rex_nx_code_swap" {swap = a}
    END {for (i in at) if (at[i] < 0x200000 || at[i] > swap - 0x200000) out++  # memcpy, memset, strncmp: no sections of their own
         printf "hot functions: %d, swap code at 0x%x, %d not in between\n", n, swap, out; exit !(n && out * 100 < n)}' ||
    { echo "the hot functions have less than 2 MB of other code around them: tools/hot_order.py"; rm -f "$BUILD/tmnt.nro"; exit 1; }
ls -la "$BUILD"/tmnt.nro "$BUILD"/tmnt.elf 2>/dev/null || true
sha1sum "$BUILD"/tmnt.nro 2>/dev/null || true
# What hbmenu will show; the NACP version must be this build's.
python3 "$SRC/tools/nro_nacp.py" "$BUILD/tmnt.nro" "$VERSION"

# Staging next to the NRO in $BUILD/stage/: the card folder sdmc:/switch/tmnt/shaders/ is only the fallback of an
# NRO without shaders; the copy keeps that folder current.
STAGE=$BUILD/stage
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -r "$ROMFS/shaders" "$STAGE/shaders"
cp "$BUILD/tmnt.nro" "$STAGE/tmnt.nro"
touch "$STAGE/deko3d"
echo "stage: $STAGE ($(ls "$STAGE/shaders" | wc -l) shaders)"
