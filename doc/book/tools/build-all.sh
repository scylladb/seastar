#!/bin/bash
# Build every edition of the book, and its covers, into one output
# directory (by default, doc/book/build):
#
#   book.pdf               the PDF, 7x10 inches, in color, with the cover first
#   book-a4.pdf, book-letter.pdf
#                          the PDF on A4 and US Letter pages, for printing at home
#   book.html, book-html/  the web editions: one page, and a page per chapter
#   book.epub              the e-book (Kindles read it too, through Amazon's Send to
#                          Kindle)
#   book.md, book.txt      Markdown and plain text
#   cover.pdf, cover.png   the front cover alone
#   book-gray.pdf          the grayscale PDF: the printed book's interior
#   print-cover.pdf        the printed book's whole cover: back, spine and front
#   solutions.pdf          the book of solutions to the exercises
#   site/                  a web site of the editions, with a landing page
#                          (tools/site.py), to serve or to copy into a site
#
# It runs tools/build.py several times, because the grayscale edition, the
# other page sizes and the solutions need options of their own. The grayscale
# PDF comes before the print cover, whose spine is as wide as that PDF's page
# count requires.
#
# The builds run in parallel, BUILD_JOBS at a time (by default 5, all of
# them; each LaTeX run takes about 800 MB of memory and one core). Each builds into a
# directory of its own under OUTDIR/parts, since they would otherwise write
# the same intermediate files, and the editions are then copied into OUTDIR.
# The directories stay, so that the next build only redoes what changed.
#
# The site's landing page says which commit the book was built from. With
# --repo, a GitHub repository (OWNER/NAME) that has the commit, such as
# scylladb/seastar, the page links to the commit there.
#
# Usage: tools/build-all.sh [--repo OWNER/NAME] [OUTDIR]
set -e
book=$(cd "$(dirname "$0")/.." && pwd)
repo=()
if [ "$1" = --repo ]; then
    repo=(--repo "$2")
    shift 2
fi
out=$(realpath -m "${1:-$book/build}")
build=$book/tools/build.py
jobs=${BUILD_JOBS:-5}
formats=pdf,html,html-chapters,epub,md,txt,cover
# Make the directories of Shoal's earlier versions once, before the builds,
# which would otherwise all make the missing ones at the same time.
"$book/tools/shoal_versions.py" ensure

# Each part: its name, then build.py's arguments (without the output
# directory), then the files it makes, which are copied into OUTDIR.
parts=(
    "main|--formats $formats|book.pdf book.html book-html book.epub book.md book.txt cover.pdf cover.png"
    "gray|--gray --formats pdf,print-cover|book-gray.pdf print-cover.pdf"
    "a4|--paper a4|book-a4.pdf"
    "letter|--paper letter|book-letter.pdf"
    "solutions|--solutions|solutions.pdf"
)
mkdir -p "$out/parts"
for part in "${parts[@]}"; do
    IFS='|' read -r name args files <<< "$part"
    # Wait for a free slot.
    while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do
        wait -n || true
    done
    # Each build records its exit status in a file, since "wait -n" above
    # may collect it before the loop below could.
    rm -f "$out/parts/$name.status"
    (
        # shellcheck disable=SC2086
        "$build" $args "$out/parts/$name" > "$out/parts/$name.log" 2>&1
        echo $? > "$out/parts/$name.status"
    ) &
done
wait
failed=0
for part in "${parts[@]}"; do
    IFS='|' read -r name args files <<< "$part"
    if [ "$(cat "$out/parts/$name.status" 2>/dev/null)" = 0 ]; then
        echo "built $name"
    else
        echo "build-all.sh: $name failed; the end of $out/parts/$name.log:" >&2
        tail -20 "$out/parts/$name.log" >&2
        failed=1
    fi
done
[ "$failed" = 0 ] || exit 1
for part in "${parts[@]}"; do
    IFS='|' read -r name args files <<< "$part"
    for f in $files; do
        src=$out/parts/$name/$f
        rm -rf "${out:?}/$f"
        cp -a "$src" "$out/$f"
        echo "$out/$f"
    done
done
"$book/tools/site.py" "${repo[@]}" "$out" "$out/site"
echo "$out/site"
