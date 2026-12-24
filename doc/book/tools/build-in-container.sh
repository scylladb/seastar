#!/bin/bash
# Build every edition of the book and its web site (tools/build-all.sh) in
# a fresh Fedora container, on a machine that has none of the packages the
# build needs, only podman: this script installs them in the container
# (about 530 MB to download), and then builds; about six minutes in all,
# on a machine with eight cores. Seastar's documentation job uses it to
# publish the book.
#
# The container runs as root, which rootless podman maps to the user who
# runs this script, so the files it writes belong to that user.
#
# Usage: tools/build-in-container.sh [--repo OWNER/NAME] [OUTDIR]
#
# The arguments are as for tools/build-all.sh: OUTDIR is by default
# doc/book/build, and the web site is OUTDIR/site, whose landing page, with
# --repo, links to the commit in that GitHub repository. BUILD_JOBS is
# passed on to tools/build-all.sh.
#
# A daily job rebuilds the book every day, though it rarely changes. So
# after a build, OUTDIR/.built-from records the git hash of doc/book (the
# book reads nothing outside it), and the next run builds nothing if
# doc/book is the same, without uncommitted changes, and OUTDIR/site is
# still there.
set -e
book=$(cd "$(dirname "$0")/.." && pwd)
repo=()
if [ "$1" = --repo ]; then
    repo=(--repo "$2")
    shift 2
fi
out=$(realpath -m "${1:-$book/build}")
image=${BOOK_IMAGE:-docker.io/library/fedora:44}
# The whole repository, so that git can tell tools/site.py the commit.
root=$(git -C "$book" rev-parse --show-toplevel 2>/dev/null || echo "$book")

# The packages of README.md's "Prerequisites"; when one list changes,
# change the other too.
packages=(
    pandoc-cli pandoc-pdf python3-pandocfilters python3-pyyaml
    texlive-koma-script texlive-microtype
    texlive-libertinus-fonts texlive-libertinus-otf texlive-sourcecodepro
    texlive-framed texlive-tcolorbox texlive-upquote texlive-fvextra
    texlive-selnolig texlive-pdfpages texlive-eso-pic texlive-pdflscape
    texlive-enumitem texlive-titlesec texlive-booktabs texlive-footnotehyper
    texlive-xurl librsvg2-tools poppler-utils ghostscript ImageMagick
    patch git
)

stamp=$out/.built-from
built_from=
if [ -z "$(git -C "$book" status --porcelain -- . 2>/dev/null)" ]; then
    tree=$(git -C "$book" rev-parse HEAD:./ 2>/dev/null) &&
        built_from="$tree ${repo[*]}"
fi
if [ -n "$built_from" ] && [ -d "$out/site" ] &&
        [ "$(cat "$stamp" 2>/dev/null)" = "$built_from" ]; then
    echo "build-in-container.sh: doc/book is unchanged since $out/site was built"
    exit 0
fi
rm -f "$stamp"
mkdir -p "$out"
mounts=(-v "$root:$root")
case "$out/" in
    "$root"/*) ;;
    *) mounts+=(-v "$out:$out") ;;
esac
# label=disable: on hosts with SELinux, the container may read and write
# the mounted directories without relabeling them.
podman run --rm --security-opt label=disable "${mounts[@]}" -w "$book" \
    ${BUILD_JOBS:+-e BUILD_JOBS="$BUILD_JOBS"} -e PACKAGES="${packages[*]}" \
    "$image" bash -c 'dnf install -y -q $PACKAGES && tools/build-all.sh "$@"' \
    bash "${repo[@]}" "$out"
[ -z "$built_from" ] || echo "$built_from" > "$stamp"
