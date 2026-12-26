#!/bin/bash
# Copies the staged Switch build to the console and verifies every file by SHA-1 (run in WSL as root).
#   switch/deploy.sh [push|clean|game|logs]   console: TMNT_FTP=ip:port
# push: tmnt.nro (NACP version checked first) and the deko3d marker, each through switch/push_verified.sh (.part
#       upload, read-back, SHA-1, rename). Then clean. The shaders are inside the NRO (romfs:/shaders/).
# clean: deletes older versions, /switch/tmnt-<number>*.nro and /switch/tmnt-<number>*/tmnt*.nro with the empty folder:
#       a second entry in hbmenu gets started by mistake. /switch/tmnt itself is never touched.
# game: the extracted game ($TMNT_ROOT/src/game/extracted) -> sdmc:/switch/tmnt/game/, file by file, verified.
# logs: tmnt_log_<build id>.txt, tmnt_rex_log.txt and tmnt_stacks_<build id>.bin -> switch/logs/ (git-ignored).
set -eu
cd "$(dirname "$0")/.."
export CLX_FTP=${TMNT_FTP:?set it to ip:port of the FTP server on the console}
BUILD=${SWITCH_BUILD_DIR:-${TMNT_ROOT:-/root/tmntu}/src/out/build/switch}
STAGE=$BUILD/stage
GAME=${TMNT_GAME_DIR:-${TMNT_ROOT:-/root/tmntu}/src/game/extracted}
P=switch/push_verified.sh
ftp_names() { curl -sS -m 20 "ftp://$CLX_FTP$1/" | tr -d '\r' | awk '{print $NF}'; }
clean_old() {
    local n f cmds
    # Kefir Hub may have closed its FTP after the upload: an empty list would then look like a clean card.
    curl -sS -m 20 --connect-timeout 6 "ftp://$CLX_FTP/switch/" -o /dev/null || { echo "old versions NOT checked: no FTP"; return 1; }
    for n in $(ftp_names /switch | awk '/^tmnt-[0-9]/'); do
        cmds=()
        case "$n" in
            *.nro) cmds=(-Q "DELE /switch/$n") ;;
            *) for f in $(ftp_names "/switch/$n" | awk '/^tmnt.*\.nro$/'); do cmds+=(-Q "DELE /switch/$n/$f"); done
               cmds+=(-Q "*RMD /switch/$n") ;;  # refused when the folder holds anything else
        esac
        curl -sS -m 30 "${cmds[@]}" "ftp://$CLX_FTP/switch/" -o /dev/null && echo "removed old version: /switch/$n"
    done
    echo "TMNT entries left: $(ftp_names /switch | awk '/^tmnt/' | tr '\n' ' ')"
}
case "${1:-push}" in
    push)
        VERSION=$(grep -o 'TMNT_VERSION "[^"]*"' "$BUILD/tmnt_version.h" | cut -d'"' -f2)
        python3 tools/nro_nacp.py "$STAGE/tmnt.nro" "$VERSION"
        bash $P "$STAGE/tmnt.nro" /switch/tmnt/tmnt.nro nro "$STAGE/deko3d" /switch/tmnt/deko3d
        # Symbols for the crash reports and profiles of the one version on the console, and its build id (the names of
        # its logs); no older ones are kept.
        rm -rf switch/logs/elf && mkdir -p "switch/logs/elf/$VERSION"
        cp "$BUILD/tmnt.elf" "$BUILD/tmnt_version.h" "switch/logs/elf/$VERSION/"
        echo "pushed version $VERSION"
        clean_old
        ;;
    clean) clean_old ;;
    game)
        args=()
        while IFS= read -r f; do args+=("$GAME/$f" "/switch/tmnt/game/$f"); done < <(cd "$GAME" && find . -type f | sed 's#^\./##')
        while IFS= read -r d; do curl -s --ftp-create-dirs "ftp://$CLX_FTP/switch/tmnt/game/$d/" -o /dev/null || true; done < <(cd "$GAME" && find . -type d | sed 's#^\./##;s#^\.$##')
        bash $P "${args[@]}"
        ;;
    logs)
        mkdir -p switch/logs
        # The game's log is tmnt_log_<build id>.txt (switch_nx.cpp open_log): the id of the pushed build.
        ID=$(cat switch/logs/elf/*/tmnt_version.h 2>/dev/null | grep -o 'TMNT_BUILD_ID "[^"]*"' | cut -d'"' -f2 || true)
        # No push from here (no id): the newest tmnt_log_*.txt on the console, by the build time at the end of its name
        # (<version>-<YYYYMMDDTHHMMZ>; a version sort would put 0.100 before 0.99).
        [ -n "$ID" ] || ID=$(curl -sS "ftp://$CLX_FTP/switch/tmnt/" | tr -d '\r' | awk '{print $NF}' |
            sed -n 's/^tmnt_log_\(.*-\([0-9]\{8\}T[0-9]\{4\}Z\)\)\.txt$/\2 \1/p' | sort | tail -n 1 | cut -d' ' -f2 || true)
        for log in "tmnt_log${ID:+_$ID}.txt" tmnt_rex_log.txt "tmnt_stacks${ID:+_$ID}.bin"; do
            curl -sS -o "switch/logs/$log" "ftp://$CLX_FTP/switch/tmnt/$log" && echo "switch/logs/$log" || true
        done
        ;;
    *) sed -n '2,10p' "$0"; exit 1 ;;
esac
