# shellcheck shell=sh disable=SC2034,SC2154
# The game's details for the packaging and check scripts (sourced, with
# $here set to tools/player-kit and $game to the game's id). The family's
# shared script, with a Switch game's inputs (a folder of NSP files and keys,
# or an extracted game) and licences: what differs is in tools/game.conf,
# which this reads.
# Everything game-specific in a download comes from there: the README
# templates' @NAME@ places and @IF@ blocks (fill), the licences the game adds
# (add_licences) and kit/game.txt (write_game_txt), which is all the launcher
# knows about the game (tools/player-kit/launcher/ADOPTING.md).

# What game.conf may leave out (its header says what each is).
game_defaults() {
    TITLE=; PACKAGE=; EXE=; BOOT=; BUILD_TITLE=; RELEASE=; PRODUCT=; DISC_VERSION=; STUDIO=
    TAG_PREFIX=v; VERSION_SED=; CHANGELOG=CHANGELOG.md
    COMPILE_MEMORY_MB=1200; BUILD_SPACE_MB=2048; CACHE_MB=4096; DATA_FOLDER=
    KIT_CMAKE_ARGS=; KIT_HEADERS=; EXTRA_LICENCES=; EXTRA_COMPONENTS=
    DEVELOPMENT=
    USAGE_EXIT=1; IDENTIFY_STANDIN_EXIT=2; IOS=1; IOS_SELFTEST_LINES=
}
game_licences() { :; }
CI_SANITIZE=0
CI_TSAN=0
ci_checks() { :; }

. "$here/../game.conf"
[ -n "${REPO:-}" ] && [ -n "${GAMES:-}" ] || { echo "tools/game.conf sets no REPO or GAMES" >&2; exit 2; }
game_known=no
for known in $GAMES; do [ "$known" = "${game:-}" ] && game_known=yes; done
[ "$game_known" = yes ] || { echo "unknown game '${game:-}' (one of: $GAMES)" >&2; exit 2; }
game_defaults
game_details
for v in TITLE PACKAGE EXE BOOT BUILD_TITLE RELEASE PRODUCT DISC_VERSION STUDIO VERSION_SED; do
    eval "[ -n \"\${$v}\" ]" || { echo "tools/game.conf gives $game no $v" >&2; exit 2; }
done

# Fills a template: each @NAME@ with the value below (an unknown name stops
# it), and keeps the lines between `@IF NAME@` (or `@IF NAME=value@`, or
# `@IF !NAME@`) and `@ELSE@` or `@END@` only when that holds (a flag holds
# when it's neither empty nor 0); those three stand alone on their lines,
# unnested.
fill() {
    (
        export FILL_GAME="$game" FILL_TITLE="$TITLE" FILL_PACKAGE="$PACKAGE" FILL_EXE="$EXE" FILL_EXE_LINUX="${EXE%.exe}" \
               FILL_BOOT="$BOOT" FILL_BUILD_TITLE="$BUILD_TITLE" FILL_RELEASE="$RELEASE" FILL_STUDIO="$STUDIO" FILL_REPO="$REPO" \
               FILL_EXTRA_COMPONENTS="$EXTRA_COMPONENTS" FILL_DEVELOPMENT="$DEVELOPMENT" \
               FILL_DATA_FOLDER="$DATA_FOLDER" FILL_PRODUCT="$PRODUCT" FILL_IOS="$IOS" \
               FILL_VERSION="${version:-}" FILL_TAG="$TAG_PREFIX${version:-}" FILL_CHANGELOG="$CHANGELOG"
        awk '
        function stop(text) { printf "fill: %s:%d: %s\n", FILENAME, FNR, text > "/dev/stderr"; failed = 1; exit 1 }
        function known(name) { if (!(("FILL_" name) in ENVIRON)) stop("no value for @" name "@") }
        function holds(test,   name, want, negate, equal) {
            negate = sub(/^!/, "", test)
            name = test; want = ""
            equal = index(test, "=")
            if (equal) { name = substr(test, 1, equal - 1); want = substr(test, equal + 1) }
            known(name)
            if (equal) return (ENVIRON["FILL_" name] == want) != negate
            return (ENVIRON["FILL_" name] != "" && ENVIRON["FILL_" name] != "0") != negate
        }
        function subst(line,   out, i, rest, j, name) {
            out = ""
            while ((i = index(line, "@")) > 0) {
                rest = substr(line, i + 1)
                j = index(rest, "@")
                if (j == 0) break
                name = substr(rest, 1, j - 1)
                if (name ~ /^[A-Z][A-Z0-9_]*$/) {
                    known(name)
                    out = out substr(line, 1, i - 1) ENVIRON["FILL_" name]
                    line = substr(rest, j + 1)
                } else {
                    out = out substr(line, 1, i)
                    line = rest
                }
            }
            return out line
        }
        { sub(/\r$/, "") }
        /^@IF [^@]*@$/ { if (open) stop("@IF@ inside @IF@"); open = 1; seen_else = 0; keep = holds(substr($0, 5, length($0) - 5)); next }
        /^@ELSE@$/     { if (!open || seen_else) stop("unexpected @ELSE@"); seen_else = 1; keep = !keep; next }
        /^@END@$/      { if (!open) stop("@END@ without @IF@"); open = 0; next }
        !open || keep  { print subst($0) }
        END { if (!failed && open) { printf "fill: %s: @IF@ without @END@\n", FILENAME > "/dev/stderr"; exit 1 } }
        ' "$1"
    )
}

dependency_source() (
    build=$1; dependency=$2; fetched=$3
    source=$(sed -n "s/^FETCHCONTENT_SOURCE_DIR_$dependency:[^=]*=//p" "$build/CMakeCache.txt") || exit 1
    printf '%s\n' "${source:-$build/_deps/$fetched}"
)

# The licences of what every download holds, by component, into <lic>
# (LICENSES/, or the app's Contents/Resources/LICENSES):
#   add_licences <lic> <build dir> <source root>
# The project's own (LICENSE, and the notices of what it took over); SDL3, Dear ImGui, Vulkan-Headers and volk (the
# launcher's and the game's); AMD FidelityFX FSR 1 and SMAA (the picture;
# MIT, as CMake fetched them into _deps/qilin_post); then the game's own
# (game.conf's game_licences, which must make every EXTRA_LICENCES file).
# The bundled compiler's are each script's own.
add_licences() {
    lic=$1; build=$2; src=$3
    mkdir -p "$lic/$PACKAGE" "$lic/SDL3" "$lic/Dear ImGui" "$lic/Vulkan-Headers" "$lic/volk" \
             "$lic/AMD FidelityFX FSR 1" "$lic/AMD FidelityFX FSR 3" "$lic/SMAA"
    cp "$src/LICENSE" "$lic/$PACKAGE/LICENSE.txt"
    cp "$src/THIRD-PARTY-NOTICES.md" "$lic/$PACKAGE/THIRD-PARTY-NOTICES.txt"  # what the runtime took over, whose licences ask for it
    sdl=$(dependency_source "$build" SDL3 sdl3-src)
    cp "$sdl/LICENSE.txt" "$lic/SDL3/"
    imgui=$(dependency_source "$build" IMGUI imgui-src)
    cp "$imgui/LICENSE.txt" "$lic/Dear ImGui/"
    headers=$(dependency_source "$build" VULKANHEADERS vulkanheaders-src)
    cp "$headers/LICENSE.md" "$lic/Vulkan-Headers/"
    cp -R "$headers/LICENSES" "$lic/Vulkan-Headers/"  # (the texts themselves: LICENSE.md only names them)
    volk=$(dependency_source "$build" VOLK volk-src)
    cp "$volk/LICENSE.md" "$lic/volk/"
    cp "$build/_deps/qilin_post/fsr1/license.txt" "$lic/AMD FidelityFX FSR 1/LICENSE.txt"
    cp "$src/third_party/fsr3/LICENSE.txt" "$lic/AMD FidelityFX FSR 3/LICENSE.txt"
    cp "$build/_deps/qilin_post/smaa/LICENSE.txt" "$lic/SMAA/LICENSE.txt"
    game_licences "$lic" "$build" "$src"
    printf '%s\n' "$EXTRA_LICENCES" | while IFS= read -r f; do
        [ -z "$f" ] || [ -s "$lic/$f" ] || { echo "game.conf's game_licences made no LICENSES/$f" >&2; exit 1; }
    done || exit 1
}

# Writes kit/game.txt, one name=value a line:
#   write_game_txt <file> <exe> <compiler> [<compiler_args>]
# with Windows line ends where GAME_TXT_CRLF=1. Every key is written, the
# launcher's defaults too, so the file says the whole story: the game's
# names, the files it builds from (a folder: the player's NSP files with
# their keys, or the folder they extracted them into; `build` is the kit's
# qilin's known build, which `qilin identify --build` checks), how it is
# extracted and recompiled (game.conf's game_steps), what a compile needs,
# how the game starts (the extracted game's folder: run_args), where its
# saves go (data_folder, when game.conf sets DATA_FOLDER), whether "Play on
# iPad" is offered (ios) and where releases are published.
write_game_txt() {
    {
        printf 'game=%s\ntitle=%s\nexe=%s\nboot=%s\n' "$game" "$TITLE" "$2" "$BOOT"
        printf 'build=%s\nproduct=%s\ndisc_version=%s\nrelease=%s\n' "$BUILD_TITLE" "$PRODUCT" "$DISC_VERSION" "$RELEASE"
        printf 'package=%s\nrepo=%s\nrelease_tag_prefix=%s\nrelease_asset_prefix=%s-\n' "$PACKAGE" "$REPO" "$TAG_PREFIX" "$PACKAGE"
        printf 'input=folder\ninput_noun=game folder\n'
        printf 'input_hint=Choose the extracted 1.3.0 build (exefs and romfs), its collection folder, or the folder holding your NSP files and console keys.\n'
        printf 'identify={qilin} identify {input} --json --build {game:build}\n'
        printf 'build_time=half an hour or more, longer on a slower PC or one busy with other work\n'
        game_steps
        printf 'compile_memory_mb=%s\nbuild_space_mb=%s\ncache_mb=%s\nrun_args=--game {work}/game\n' "$COMPILE_MEMORY_MB" "$BUILD_SPACE_MB" "$CACHE_MB"
        if [ -n "$DATA_FOLDER" ]; then printf 'data_folder=%s\n' "$DATA_FOLDER"; fi
        printf 'ios=%s\n' "$IOS"
        printf 'crash_report=1\n'
        printf 'compiler=%s\n' "$3"
        if [ -n "${4:-}" ]; then printf 'compiler_args=%s\n' "$4"; fi
    } | if [ "${GAME_TXT_CRLF:-0}" = 1 ]; then sed 's/$/\r/'; else cat; fi > "$1"
}
