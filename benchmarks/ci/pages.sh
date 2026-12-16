# The main and PR reporting workflows hold the same concurrency group while
# updating the history branch and deploying its site.
prepare_pages_state() {
    local state=$1
    if git show-ref --verify --quiet refs/remotes/origin/gh-pages; then
        git worktree add --detach "$state" refs/remotes/origin/gh-pages
    else
        git worktree add --orphan -b gh-pages "$state"
    fi
}

publish_pages_state() {
    local state=$1 data_dir=$2
    git -C "$state" add -- "$data_dir"
    if ! git -C "$state" diff --cached --quiet; then
        git -C "$state" -c user.name='github-actions[bot]' \
            -c user.email='41898282+github-actions[bot]@users.noreply.github.com' \
            commit -m "Archive benchmark results from run $GITHUB_RUN_ID"
        git push origin "$(git -C "$state" rev-parse HEAD):refs/heads/gh-pages"
    fi
    {
        echo "artifact=github-pages-${GITHUB_RUN_ATTEMPT}"
        echo "revision=$(git -C "$state" rev-parse HEAD)"
        echo "source=$(git rev-parse HEAD)"
    } >> "$GITHUB_OUTPUT"
}
