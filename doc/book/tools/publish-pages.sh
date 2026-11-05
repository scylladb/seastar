#!/bin/bash
# Publish the book's editions on GitHub Pages, as the site that
# tools/site.py makes: a landing page that links every edition.
#
# Usage: tools/publish-pages.sh OWNER/NAME [NOTE]
#
# Run tools/build-all.sh first: this script builds nothing. It makes the
# site from build/ (or $BUILD_DIR), and force-pushes it to the branch
# gh-pages of the GitHub repository OWNER/NAME, as the branch's only
# commit, so that old editions don't pile up in the repository. NOTE is a
# sentence of HTML for the end of the landing page, such as where the
# draft is being reviewed. Then the script waits for GitHub to build the
# site, and checks that it serves every file as published.
#
# The repository's Pages must serve the branch: in its settings, under
# Pages, "Deploy from a branch", gh-pages, and the folder "/ (root)". The
# script needs git, with permission to push to the repository over SSH,
# and GitHub's command-line tool, gh, logged in.
set -e
[ $# -ge 1 ] && [ $# -le 2 ] || { echo "usage: $0 OWNER/NAME [NOTE]" >&2; exit 1; }
repo=$1
note=${2:-}
book=$(cd "$(dirname "$0")/.." && pwd)
build=$(realpath "${BUILD_DIR:-$book/build}")
# The branch's working copy, kept between runs.
pages=$build/gh-pages
url=$(gh api "repos/$repo/pages" --jq .html_url 2>/dev/null) || {
    echo "publish-pages.sh: GitHub Pages isn't enabled for $repo" >&2; exit 1; }
url=${url%/}

"$book/tools/site.py" --repo "$repo" --note "$note" "$build" "$build/site-pages"
if [ ! -d "$pages/.git" ]; then
    git init -q -b gh-pages "$pages"
fi
find "$pages" -mindepth 1 -maxdepth 1 ! -name .git -exec rm -rf {} +
cp -a "$build/site-pages/." "$pages/"
rm -rf "$build/site-pages"
git -C "$pages" add -A
commit=$(git -C "$book" rev-parse --short=9 HEAD)
if git -C "$pages" rev-parse -q --verify HEAD >/dev/null; then
    git -C "$pages" commit -q --amend -m "The book's editions, from commit $commit"
else
    git -C "$pages" commit -q -m "The book's editions, from commit $commit"
fi
git -C "$pages" push -q --force "git@github.com:$repo.git" gh-pages 2>&1 | grep -v '^remote:' || true
echo "published $(git -C "$pages" rev-parse --short HEAD), from commit $commit, to $url"

# GitHub builds the site after the push.
sleep 5
status=
for i in $(seq 1 60); do
    status=$(gh api "repos/$repo/pages/builds/latest" -q .status 2>/dev/null || true)
    case "$status" in built|errored) break;; esac
    sleep 10
done
echo "GitHub's build of the site: $status"
# GitHub's content delivery network may serve the old copies for a few
# minutes after the build.
bad=0
files=$(cd "$pages" && find . -type f ! -path './.git/*' ! -name .nojekyll | sed 's|^\./||')
for f in $files; do
    ok=
    for try in 1 2 3 4 5 6; do
        if curl -sf "$url/$f" | cmp -s - "$pages/$f"; then ok=1; break; fi
        sleep 20
    done
    [ -n "$ok" ] || { echo "not served as published: $url/$f"; bad=1; }
done
[ $bad = 0 ] && echo "the site serves all $(echo "$files" | wc -w) files as published"
exit $bad
