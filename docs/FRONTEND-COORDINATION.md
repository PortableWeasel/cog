# Coordinating Cog and its frontends

Cog publishes the SDK. Cog GUI and cog-tui-minimal independently consume its installed headers, CMake packages and libraries. An internal change in one frontend does not require rebuilding the other. The compact workbench is a branch and worktree of Cog GUI. Include it when the change affects that branch.

## Select the revisions

At the start of cross-repository work and again before integration or handoff, fetch each participating repository. Use the remote default branch (currently `origin/main` in all three) as the integrated baseline. For a feature spanning repositories, name the intended branch in each repository and the Cog commit that provides the contract. Branch names can differ. A README commit identifies a known API baseline and can predate the current integration target.

From the workspace, inspect each participating checkout. The example compares the GUI checkout to the integrated GUI baseline. Substitute the agreed feature ref when testing a paired change.

```sh
repo=cog-gui
target=origin/main
git -C "$repo" fetch origin &&
  git -C "$repo" status --short --branch &&
  git -C "$repo" rev-list --left-right --count "$target"...HEAD &&
  git -C "$repo" rev-parse "$target" HEAD
```

The first count is target commits missing locally. The second is local commits beyond the target. Two zeros mean the commits match. For a clean checkout tracking the selected branch that is only behind, use `git merge --ff-only "$target"` inside it. For diverged feature work, integrate the target on the feature branch and retest. Preserve staged and uncommitted changes. Use a separate worktree when an exact target revision is needed alongside ongoing work. If the fetch fails, report the last known revision and leave remote freshness unverified.

## Build the revisions you selected

1. Select an installed SDK that matches the Cog revision, dependency profile, and build flags. If a new SDK is needed, verify the source worktree and initialize the recorded submodule revisions on the Cog side. Produce the artifact required by the consumer. When the SDK changes, use a fresh install prefix and consumer build directory to avoid leftover headers and cached package paths. Record the Cog SHA and prefix together.
2. For GUI, follow the checkout's Cog integration and development guides. In the primary GUI workflow, the Cog side supplies a verified shared CPack distribution using [Cog's packaging procedure](PACKAGING.md). The GUI consumes the extracted package and follows its own build, browser validation, and review procedure, including LAN and Tailscale reachability. Use checkout-specific instructions and build output for another affected GUI worktree.
3. For TUI, configure with the installed Cog prefix in `CMAKE_PREFIX_PATH`, set the runtime library path as documented in its README, build and run CTest. For the installed-command workflow, `scripts/cog-update` builds from `COG_SOURCE_DIR` and refreshes the local installation. Fetch and select the source revision first.
4. Check the consumer's `cog-*_DIR` entries in its CMake cache resolve inside the intended SDK. Restart the affected application from the rebuilt output and exercise the changed workflow with the deterministic mock.

## Integrate and hand off

For a public contract change, track the Cog work and link affected frontend tasks by repository and ticket or review ID. Land compatible Cog additions first, then the consumers. For removals, migrate the affected consumers before removing the old contract. Run Cog's affected contract and external-consumer tests and build and test each affected frontend against the candidate SDK. Keep a frontend failure visible on the linked work until resolved.

Record the target refs, full tested commit SHA for each participating repository, any local edits, SDK prefix/profile, checks run and results in the handoff. Local edits make the evidence provisional until committed and retested. Fetch again and compare the target SHAs with the recorded ones. If a target moved, integrate it and repeat the affected checks before reporting compatibility with the latest version.
