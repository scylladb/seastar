#!/bin/bash

# Script for pulling a github pull request
# along with generating a merge commit message.
# Example usage for pull request #6007:
#
# git checkout master
# git pull
# ./scripts/pull_github_pr.sh 6007
#
# By default a single-commit pull request is cherry-picked, while a
# multi-commit one is merged with a merge commit. With --squash all the
# commits of the pull request are squashed into a single commit that uses
# the pull request cover letter (its title and description) as the message:
#
# ./scripts/pull_github_pr.sh --squash 6007
#
# Cherry-picking and squashing create a new commit, so github would show the
# pull request as "closed with unmerged commits" once it is pushed. To have it
# shown as merged, the script replaces the pull request's original branch with
# the new commit. Use --no-push-original-branch to skip this step:
#
# ./scripts/pull_github_pr.sh --no-push-original-branch 6007

set -e

usage() {
    echo "Usage: $0 [--squash] [--no-push-original-branch] <pull-request-number>"
}

SQUASH=
PUSH_ORIGINAL_BRANCH=yes
while [[ "$1" == -* ]]; do
    case "$1" in
        --squash)
            SQUASH=yes
            ;;
        --no-push-original-branch)
            PUSH_ORIGINAL_BRANCH=
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option $1"
            usage
            exit 1
            ;;
    esac
    shift
done

gh_hosts=~/.config/gh/hosts.yml
FORCE="$2"

if [[ ( -z "$GITHUB_LOGIN" || -z "$GITHUB_TOKEN" ) && -f "$gh_hosts" ]]; then
    GITHUB_LOGIN=$(awk '/user:/ { print $2 }' "$gh_hosts")
    GITHUB_TOKEN=$(awk '/oauth_token:/ { print $2 }' "$gh_hosts")
fi

if [[ -z "$GITHUB_LOGIN" || -z "$GITHUB_TOKEN" ]]; then
    echo 'Please set $GITHUB_LOGIN and $GITHUB_TOKEN'
    exit 1
fi

if [[ -z "$1" ]]; then
    echo Please provide a github pull request number
    usage
    exit 1
fi

for required in jq curl; do
    if ! type $required >& /dev/null; then
        echo Please install $required first
        exit 1
    fi
done

do_curl() {
    curl --user "${GITHUB_LOGIN}:${GITHUB_TOKEN}" "$@"
}


NL=$'\n'

PR_NUM="$1"
# convert full repo URL to its project/repo part, in case of failure default to origin/master:
REMOTE_SLASH_BRANCH="$(git rev-parse --abbrev-ref --symbolic-full-name @{upstream} \
     || git rev-parse --abbrev-ref --symbolic-full-name master@{upstream} \
     || echo 'origin/master')"
REMOTE="${REMOTE_SLASH_BRANCH%/*}"
REMOTE_URL="$(git config --get "remote.$REMOTE.url")"
PROJECT=`sed 's/git@github.com://;s#https://github.com/##;s/\.git$//;' <<<"${REMOTE_URL}"`
PR_PREFIX=https://api.github.com/repos/$PROJECT/pulls

echo "Fetching info on PR #$PR_NUM..."
PR_DATA="$(do_curl -s "$PR_PREFIX/$PR_NUM")"
MESSAGE="$(jq -r .message <<< "$PR_DATA")"
if [[ "$MESSAGE" != null ]]; then
    # Error message, probably "Not Found".
    echo "$MESSAGE"
    exit 1
fi
PR_TITLE="$(jq -r .title <<< "$PR_DATA")"
echo "    $PR_TITLE"
PR_DESCR="$(jq -r .body <<< "$PR_DATA")"
PR_LOGIN="$(jq -r .head.user.login <<< "$PR_DATA")"
echo -n "Fetching full name of author $PR_LOGIN... "
USER_NAME="$(do_curl -s "https://api.github.com/users/$PR_LOGIN" | jq -r .name)"
echo "$USER_NAME"

git fetch "$REMOTE" "pull/$PR_NUM/head"
PR_HEAD="$(git rev-parse FETCH_HEAD)"

nr_commits=$(git log --pretty=oneline HEAD..FETCH_HEAD | wc -l)

closes="${NL}${NL}Closes ${PROJECT}#${PR_NUM}${NL}"

if [[ -n "$SQUASH" ]]; then
    # Squash the whole pull request into a single commit, using the pull
    # request cover letter as the commit message. The commit is attributed
    # to the author of the pull request's first commit.
    author="$(git log --format="format:%an <%ae>" HEAD..FETCH_HEAD | tail -1)"
    # github serves the description with CRLF line endings, and reports an
    # empty cover letter as a null
    descr="${PR_DESCR//$'\r'/}"
    [[ "$descr" == null ]] && descr=""
    if ! git merge --squash FETCH_HEAD; then
        echo "Squash failed. You are now in a subshell. Resolve the conflicts and git add them, but do not commit, then exit the subshell. To give up, run git merge --abort first"
        bash
        if [[ -n "$(git ls-files --unmerged)" ]]; then
            echo "Conflicts are still unresolved"
            exit 1
        fi
        if git diff --cached --quiet; then
            echo "Nothing to commit"
            exit 1
        fi
    fi
    git commit --author="$author" -m "$PR_TITLE" -m "${descr}${closes}"
elif [[ $nr_commits == 1 ]]; then
    commit=$(git log --pretty=oneline HEAD..FETCH_HEAD | awk '{print $1}')
    message="$(git log -1 "$commit" --format="format:%s%n%n%b")"
    # Already there if a previous run pushed its result to the original branch
    if grep -qxF "Closes ${PROJECT}#${PR_NUM}" <<< "$message"; then
        closes=
    fi
    if ! git cherry-pick "$commit"; then
        echo "Cherry-pick failed. You are now in a subshell. Either resolve with git cherry-pick --continue or git cherry-pick --abort, then exit the subshell"
        head_before="$(git rev-parse HEAD)"
        bash
        head_after="$(git rev-parse HEAD)"
        if [[ "$head_before" = "$head_after" ]]; then
            exit 1
        fi
    fi
    git commit --amend -m "${message}${closes}"
else
    git merge --no-ff --log=1000 FETCH_HEAD -m "Merge '$PR_TITLE' from $USER_NAME" -m "${PR_DESCR}${closes}"
fi

# Replace the original branch of the pull request with HEAD
push_original_branch() {
    local repo_url ref commit i

    if [[ "$(jq -r .state <<< "$PR_DATA")" != open ]]; then
        echo "PR #$PR_NUM is not open"
        return 1
    fi
    # Use the same protocol (ssh or https) as the upstream remote
    if [[ "$REMOTE_URL" == https://* ]]; then
        repo_url="$(jq -r .head.repo.clone_url <<< "$PR_DATA")"
    else
        repo_url="$(jq -r .head.repo.ssh_url <<< "$PR_DATA")"
    fi
    ref="$(jq -r .head.ref <<< "$PR_DATA")"
    if [[ "$repo_url" == null ]]; then
        echo "The source repository of PR #$PR_NUM no longer exists"
        return 1
    fi

    commit="$(git rev-parse HEAD)"
    echo "Pushing the new commit to the original branch of PR #$PR_NUM..."
    # The lease protects commits the contributor added since we fetched
    git push --force-with-lease="refs/heads/$ref:$PR_HEAD" \
        "$repo_url" "$commit:refs/heads/$ref" || return 1

    echo
    echo "Replaced the original branch of PR #$PR_NUM ($ref in $repo_url)"
    echo "with $commit (it was $PR_HEAD)."
    echo "If you amend or rebase the commit before pushing it upstream, update the branch again:"
    echo "    git push --force-with-lease=refs/heads/$ref:$commit $repo_url <new-commit>:refs/heads/$ref"

    # If github sees the upstream push before it notices the new head, it
    # closes the pull request as unmerged, so wait for it.
    for ((i = 0; i < 15; i++)); do
        if [[ "$(do_curl -s "$PR_PREFIX/$PR_NUM" | jq -r .head.sha)" == "$commit" ]]; then
            return 0
        fi
        sleep 2
    done
    echo "Warning: github has not noticed the new head yet, check the PR before pushing upstream"
}

# commentChar=auto keeps the editor's cleanup from eating lines of the pull
# request description that start with a '#', e.g. markdown headings
git -c core.commentChar=auto commit --amend # for a manual double-check

# A real merge contains the original commits, so github recognizes it as is
if [[ -n "$PUSH_ORIGINAL_BRANCH" ]] && ! git merge-base --is-ancestor "$PR_HEAD" HEAD; then
    if ! push_original_branch; then
        echo
        echo "Could not push to the original branch of PR #$PR_NUM. The local commit is fine and can be"
        echo "pushed upstream, but github may show the PR as closed with unmerged commits."
    fi
    read -r -p "Press Enter to continue " || true
fi
