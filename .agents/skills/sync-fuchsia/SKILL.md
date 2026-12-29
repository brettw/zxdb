---
name: sync-fuchsia
description: Update standalone zxdb and its imported libraries from the FUCHSIA_COMMIT baseline to the current commit of a local Fuchsia checkout.
---

# Sync standalone zxdb from Fuchsia

## Pin the range

Work from the fork root. Read the root and applicable subsystem AGENTS.md files. Use the Fuchsia checkout identified by the user or local environment. If its location is ambiguous, ask for the path. Read upstream through Git objects so local edits and subsequent branch movement cannot change the input.

Read the full commit ID from FUCHSIA_COMMIT as `base`. Resolve `target` once with `git -C "$upstream" rev-parse --verify 'HEAD^{commit}'`. Verify the baseline exists and `git -C "$upstream" merge-base --is-ancestor "$base" "$target"` succeeds. If either check fails, explain the discrepancy and ask which history to use. Equal commits mean the fork is current for this checkout.

## Port the changes

- Inventory the debugger, debug agent, shared protocol and support code under src/developer/debug. Map imported libraries using their UPSTREAM.md files and check for other copied sources or dependencies. Directory names can differ, for example downstream src/lib/fit comes from sdk/lib/fit. For third-party imports, distinguish Fuchsia integration changes or dependency rolls from libraries maintained independently.
- Compare the pinned trees with `git -C "$upstream" diff --name-status -M "$base" "$target"` and inspect relevant patches and commit history. Follow moves across directory boundaries, new dependencies, tests and build-list changes. Compare the upstream base, upstream target and current downstream implementation to distinguish local adaptations from incoming changes.
- Carry over applicable fixes, features and tests, adapting GN build changes to the standalone CMake targets. Preserve downstream capabilities and local edits when integrating overlapping changes. Account for changes that only affect Fuchsia components outside the fork.
- For copied libraries, maintain upstream APIs and behavior for the imported subset. Prefer upstream implementations, adapt downstream callers to current APIs, and include newly required files and dependencies. Preserve licenses and library boundaries. Update the affected library's provenance with its actual source revision and any remaining standalone adaptations. If a library records a different import revision, reconcile its actual imported state before changing that record.
- Apply upstream debug protocol changes across serializers, version negotiation, clients, agents and tests. Preserve compatibility for the Fuchsia protocol versions supported upstream. Older fork-only protocols and APIs need no compatibility shims.

## Finish the sync

Build the affected standalone targets and run the relevant debugger, protocol and library tests. Review the final diff against the upstream range and account for skipped changes. Advance FUCHSIA_COMMIT to the full pinned target plus a newline only after all applicable changes have been incorporated and verified. Leave the baseline in place for a partial or blocked sync. Report the range, significant ports, intentional omissions and verification results.

Commit the completed sync in the fork. Include the verified ports, updated library provenance and FUCHSIA_COMMIT together. Review the staged diff and keep unrelated work out of the commit.

Begin the sync commit body with two lines identifying the pinned Fuchsia revisions. Use `git -C "$upstream" show -s --format='%H (%cs)' "$base"` for the previous revision and repeat with `"$target"` for the new revision. This records each full upstream hash and its committer date.

```text
Previous Fuchsia commit: <base hash> (YYYY-MM-DD)
New Fuchsia commit: <target hash> (YYYY-MM-DD)
```

Leave a blank line before the changelog. From the pinned upstream range, select each patch whose changes reached the standalone product, including changes through imported libraries. Use `git -C "$upstream" log --reverse --format='%h %s' "$base..$target"` to obtain the abbreviated hashes and original subjects. Copy the selected lines verbatim into a single fenced block. Put three backticks alone on the opening and closing lines. Place one patch per line with no bullets or blank lines between entries. If only the baseline advanced, say that the range contained no product changes. Report the resulting downstream commit hash.
