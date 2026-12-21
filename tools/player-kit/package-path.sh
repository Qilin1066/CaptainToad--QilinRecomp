# shellcheck shell=sh
# An absolute filename with an existing parent, before a packer or checker changes directory.
package_path() (
    case ${1:-} in
        '') printf '%s\n' 'Choose a named package path.' >&2; exit 2 ;;
        /*|[A-Za-z]:/*) path=$1 ;;
        *) path=./$1 ;;
    esac
    parent=$(dirname "$path")
    name=$(basename "$path")
    case $name in
        .|..|/) printf '%s\n' 'Choose a named package path.' >&2; exit 2 ;;
    esac
    parent=$(CDPATH= cd "$parent" 2>/dev/null && pwd -P) || {
        printf 'Cannot open the parent folder of %s.\n' "$1" >&2
        exit 2
    }
    printf '%s/%s\n' "${parent%/}" "$name"
)

package_archive_path() (
    case ${1:-} in
        */) printf 'Choose an archive file for %s.\n' "$1" >&2; exit 2 ;;
    esac
    target=$(package_path "$1") || exit $?
    if [ -L "$target" ] || { [ -e "$target" ] && [ ! -f "$target" ]; }; then
        printf 'Choose an archive file for %s.\n' "$1" >&2
        exit 2
    fi
    printf '%s\n' "$target"
)
