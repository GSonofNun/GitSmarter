# Plan: Real Merge (No Shortcuts)

## Context

GitSmarter can stage, commit, fetch/push, FF-pull, stash, and one-shot cherry-pick/revert — but has **no real merge**. README roadmap #1 is merge with continue/abort. Without it, non-FF pull is a dead end.

This revision incorporates two independent reviews and **code validation** of every critical claim (see *Review changelog*). Several earlier crash-recovery and merge-base statements were **incorrect or unsafe**; those are fixed here before any implementation.

## Goal

Ship a **trustworthy, git-compatible merge** that:

1. Computes correct merge base(s) and a three-way tree merge
2. Writes index stages 1/2/3 + correct worktree content per conflict type
3. Survives crash/cancel mid-apply without stranded or silently wrong state
4. Supports continue / abort with sticky, high-trust UX
5. Scales without multi-GB peak memory on large trees

## Engineering Principles

| Principle | Application |
|-----------|-------------|
| **No shortcuts** | Real 3-way merge; no fail-fast-only product merge; no silent multi-base pick; no “reuse hard reset” that leaves markers |
| **Highest performance** | SHA short-circuit; compact plan memory; sorted walks; batch checkout patterns |
| **Exceptional UX** | Sticky merge chrome; unmerged visibility; merge-aware commit; abort always recovers |
| **No cargo-cult deps** | Own engine; extract line-align from `git_diff.cpp`; never shell to git |

---

## Current State (validated)

### Reuse

- Index stage bits R/W; path-then-stage sort
- `git_index_add_path` clears stages 1/2/3 → 0 — **but incomplete for resolve** (see Resolution APIs)
- `git_write_tree_from_index` refuses unmerged stages — **also rejects empty index** (`git_commit.cpp:205–208`) — must fix for empty-tree merges
- `git_commit_create_multi` (parent array, max 8 for *create*)
- `git_checkout_tree` / `update_index_from_tree` / `git_reset` — **abort must not naively call hard reset** (see Crash recovery)
- `write_file_atomic` — temp + `DeleteFile` + `MoveFile`, **no `FlushFileBuffers`**; not durable enough for merge state contract
- `git_ref_update` — no expected-old-SHA / ref lock (CAS gap)
- Worker dual enums + timer ID table; palette predicates
- `Git::MODE_GITLINK` / `MODE_EXECUTABLE` / `MODE_SYMLINK`

### Do not extend

`apply_tree_changes` mutates worktree before later conflicts can fail — partial apply risk is real. Build a dedicated engine.

### Structural bugs that merge exposes

| Issue | Evidence | Impact |
|-------|----------|--------|
| Hard reset leaves conflicted worktree | `git_reset` Hard → `git_checkout_tree(current_tree, target_tree)`; when `HEAD == ORIG_HEAD`, trees equal → **no rewrites**; markers and merge-only files remain | Abort broken if reused |
| `git_read_commit` only 2 parents | `git_objects.cpp:581–587`; further parents leave `ptr` on `parent `, so **author/committer never parse** | Merge-base timestamps wrong/zero on octopus |
| Empty write-tree forbidden | `git_write_tree_from_index` fails `entry_count == 0` | Valid empty merge tree fails |
| Resolve mode default | `git_index_add_path` only preserves mode from **stage 0** | Conflict resolve → often `100644`, loses `100755`/symlink |
| Resolve by delete | Staging absent path fails `stat_file_for_index` | Cannot resolve modify/delete by accepting deletion |
| Flat trees unsorted | `git_read_tree_flat_alloc` DFS | Must qsort before three-pointer merge |
| `GitIndexEntry` ~4KB/path | `path[4096]` | 3×92k entries ≈ **1.1GB+** if naively held |

---

## Architecture

```text
UI (palette, branch menu, status, sidebar)
        │
        ▼
git_merge / continue / abort / repo_state
        │
        ├── merge_bases (set) ── paint-down-to-common, all parents
        ├── recursive virtual base (multi-base) OR explicit refuse until ready
        ├── three_way_tree_merge (compact plan)
        ├── content_merge → write blob to ODB → sha_result
        └── apply_transaction (durable state + index-first or journal)
```

New: `src/git/git_merge.cpp` (include after git checkout/commit in `main.cpp`, or promote helpers to non-static).

---

## Phase 0 — Contracts

### API sketch

```cpp
enum class GitRepoState { Normal, Merging /* later: Rebase, CherryPick, … */ };

enum class MergeOutcome {
    UpToDate,
    FastForward,
    CleanMerge,
    Conflicts,
    MultipleBasesUnsupported,  // until recursive ships (or use recursive path)
    Failed
};

struct MergeOptions {
    bool no_ff = false;
    char theirs_label[128];     // markers + MERGE_MSG
    void (*progress)(const MergeProgress*, void*);
    void* progress_user_data;
};

struct MergeResult {
    MergeOutcome outcome;
    char merge_commit_sha[41];
    size_t conflict_count;
    size_t files_changed;
    char error_message[512];
};

// Bases are a SET — never pretend multi-base is a single SHA.
struct MergeBaseSet {
    char (*shas)[41];   // heap; caller frees via git_merge_base_set_free
    size_t count;
};
bool git_merge_bases(GitRepository* repo,
                     const char* a, const char* b,
                     MergeBaseSet* out);
void git_merge_base_set_free(MergeBaseSet* set);

// Convenience only when count == 1; fails if 0 or >1
bool git_merge_base_single(…);

bool git_merge(GitRepository* repo, const char* theirs_sha,
               const MergeOptions* options, MergeResult* result);

// Sugar over merge-aware commit when state is complete + no unmerged
bool git_merge_continue(GitRepository* repo, MergeResult* result);
bool git_merge_abort(GitRepository* repo, char* error_out, size_t error_size);

GitRepoState git_repo_state(GitRepository* repo);
bool git_merge_in_progress(GitRepository* repo);
bool git_merge_apply_complete(GitRepository* repo);  // false if incomplete journal
size_t git_merge_conflict_count(GitRepository* repo);
```

### State files (git + GitSmarter)

| File / marker | Role |
|---------------|------|
| `ORIG_HEAD` | Pre-merge HEAD (abort target commit) |
| `MERGE_HEAD` | Theirs SHA |
| `MERGE_MSG` | Default message + `# Conflicts:` list when applicable |
| `MERGE_MODE` | Omit for normal |
| **`gitsmarter/MERGE_APPLY`** (or `.git/gitsmarter-merge-apply`) | **Durable apply journal / incomplete flag** — blocks Continue until apply finished |

Continue is allowed only when:

1. `MERGE_HEAD` present  
2. Apply-incomplete marker **absent** (apply finished)  
3. Zero unmerged index stages  

### Invariants

1. **Never Continue on incomplete apply** — even if `MERGE_HEAD` exists and index has no stages 1–3.
2. **Abort always restores ORIG tree on disk** — force-checkout from `ORIG_HEAD` tree to worktree + rebuild index + remove merge-only tracked paths + delete state/journal. **Not** “call `git_reset(Hard)` when HEAD already equals ORIG_HEAD.”
3. **Merge-aware commit** when apply complete + no unmerged: two parents, message from user (or `MERGE_MSG` default for Continue sugar). **Amend blocked** during merge.
4. **Detached HEAD:** reject merge in v1.
5. **Ref update:** re-read HEAD before commit; update branch with **expected-old-SHA** (CAS); hold **index lock** across index write; write both `logs/HEAD` and branch reflog.
6. **Empty tree allowed** from write-tree (canonical empty tree object).

---

## Crash recovery & apply transaction (critical rewrite)

### Why prior order was unsafe

Review + code check:

- Writing `MERGE_HEAD` then mutating worktree, with index still the **pre-merge clean index**, means a crash mid-worktree leaves: merging state + **zero unmerged entries** → merge-aware commit could ship a **bogus merge commit** from the old index.
- Hard reset cannot clean markers when trees are equal.

### Required apply protocol

**Plan fully in memory (and ODB for new blobs) before any worktree/index mutation of merge results.**

Then either **Protocol A (preferred)** or **Protocol B**:

#### Protocol A — index-first + incomplete flag

1. Preflight (clean index/worktree, no untracked collisions, not detached, not already merging).
2. Snapshot: write `ORIG_HEAD`.
3. Write durable **`MERGE_APPLY=incomplete`** journal (list of paths that will be touched, optional).
4. Write `MERGE_HEAD` + `MERGE_MSG`.
5. **Write full post-merge index** (stages 0 / 1/2/3) under index lock — **before** worktree mutation.
6. Apply worktree from plan (clean blobs, markers, deletes).
7. Mark journal **`complete`** or delete incomplete marker.
8. On clean auto-merge: create commit + CAS ref + clear all merge state + journal.
9. On conflicts: stop at step 7 with conflicts; HEAD unchanged.

**Continue** requires journal complete (or absent after successful complete) + no unmerged.  
If `MERGE_HEAD` + incomplete journal → **only Abort** (and UI says “merge interrupted — abort to recover”).

#### Protocol B — path journal + force abort

If index-first is awkward for tooling: journal every path written/deleted; abort replays inverse from `ORIG_HEAD` tree. Still block Continue while incomplete.

### Abort implementation (dedicated, not bare `git_reset`)

```text
git_merge_abort:
  1. Read ORIG_HEAD (fail if missing)
  2. Force restore worktree to ORIG_HEAD tree:
     - checkout every path from ORIG tree (content by SHA, ignore “same tree” short-circuit
       OR checkout with old_tree = empty / force flag)
     - delete worktree paths that are tracked in current index or journal but not in ORIG tree
     - remove conflict-marker files for planned paths
  3. Rebuild index from ORIG tree (stage 0 only)
  4. Ensure HEAD still points at ORIG (it should; if not, CAS back)
  5. Delete MERGE_HEAD, MERGE_MSG, MERGE_MODE, MERGE_APPLY journal
```

Add `git_checkout_tree_force` or a parameter to **always rewrite** from tree (or pass synthetic empty old tree carefully so deletes work). Deletion of merge-added paths requires knowing them: from journal or from index-vs-ORIG-tree diff.

### Cancellation / partial failure outcomes

| Event | Outcome |
|-------|---------|
| Cancel during plan (no state files) | No-op; clean |
| Fail after incomplete marker, before index write | Abort path removes state; worktree still clean |
| Fail after index write, mid-worktree | Incomplete; Continue blocked; Abort force-restores |
| Fail during clean merge commit after apply | Startup recovery: detect MERGE_* + clean unmerged → allow Continue; if ref moved but state left → cleanup rules documented |
| User Continue while incomplete | Error: “Merge apply incomplete — Abort and retry” |

### Durable write primitive

`write_file_atomic` today: write temp → `DeleteFile(dest)` → `MoveFile` → no flush. **Window where dest is gone; not durable across power loss.**

For merge state, index, and refs used in the transaction, add **`write_file_atomic_durable`** (or upgrade carefully):

1. Write temp
2. `FlushFileBuffers` on temp handle before close
3. Prefer `ReplaceFileW` / `MoveFileEx` with appropriate flags **without deleting dest first** when possible
4. Optionally flush directory (best-effort on NTFS)

Do not claim crash-safety while still using the current helper for those files.

### Fault-injection tests (required)

Inject failure/restart after each boundary:

- after ORIG_HEAD  
- after incomplete journal  
- after MERGE_HEAD/MSG  
- after index write  
- mid-worktree (Nth file)  
- after journal complete  
- after merge commit object write, before ref CAS  
- after ref update, before state cleanup  

Assert: Continue blocked when incomplete; Abort restores clean tree matching ORIG; no bogus merge commit.

---

## Phase 1 — Merge bases & parent parsing

### Paint-down-to-common

Timestamp-ordered priority queue; flags PARENT1/PARENT2; both flags → candidate; **candidate remains a result**; mark **ancestry** STALE (wording fixed). Stop when queue all STALE. Survivors = merge base **set**.

### All parents — no silent cap of 8

Git commits may have **>8 parents**. Walker must:

- Dynamically collect **every** `parent ` line, **or**
- Hard-fail the walk if parent count exceeds a generous limit (e.g. 1024) with a clear error  

**Never** truncate to `git_commit_create_multi`’s create limit of 8.

### Parse parents + committer together

Validated bug: after two parents, `git_read_commit` leaves `ptr` on further `parent` lines → **author/committer timestamps not filled** (stay 0). Paint-down needs committer time.

**PR-1 requirement:** helper (or fix `git_read_commit`) that:

1. Reads all parent SHAs (dynamic array)
2. Parses author + committer (including timestamps)
3. Used by merge-base walker  

Prefer fixing `git_read_commit` generally (parents array + count, keep parent_sha/parent2_sha as accessors for compat) so history/FF walks also gain correctness later — scope carefully to avoid breaking all call sites at once. Minimum: dedicated `git_commit_walk_info` for the walker.

### Multi-base policy (trust)

**Do not** pick newest timestamp among bases — that is **not** git-compatible and can false-conflict or wrong-merge.

| Option | Choice for GitSmarter |
|--------|------------------------|
| A. Recursive virtual-base merge | **Target correct behavior** (git default strategy) |
| B. Explicit refuse | Acceptable interim if recursive not in first ship |

**Plan decision:**

- API always returns a **set**
- **v1 ship gate for multi-base:** implement **recursive virtual base** (merge bases pairwise into a virtual tree, then three-way with that base) — this is not optional polish if we claim git-compatible
- If recursive slips schedule: merge returns `MultipleBasesUnsupported` with a clear error — **never silent single-base pick**

Recursive can be a separate PR after single-base three-way works, but product merge must not claim full compatibility until recursive lands; UI string must say so if refusing.

### Tests

Linear; diamond; criss-cross multi-base (recursive result or refuse); **>8 parents** commit in history; octopus 3-parent; unrelated; timestamps non-zero on octopus nodes.

---

## Phase 2 — Content merge & tree plan

### Memory model (performance)

`GitIndexEntry` embeds `path[4096]` (~4KB/entry). Three full trees at kernel scale ≈ **1.1GB+** before plan/index.

**Required design for large repos:**

| Technique | Use |
|-----------|-----|
| Compact entry | `uint8_t sha[20]`, `uint32_t mode`, path as **offset into shared path arena** (or string pool) |
| Changed-path-only `MergePlan` | Only paths where base/ours/theirs not identical-take |
| Sort once | qsort compact arrays by path |
| Avoid 3 full `GitIndexEntry` copies | Prefer compact flat tree type for merge; convert at edges if needed |
| Peak memory criterion | Measure peak during merge of a large fixture; target **well under 2GB** for ~100k-file repos (e.g. <512MB plan+trees working set goal; document measured number) |

### Content ownership in the plan

Clean textual merge produces **new bytes** with no blob yet.

**Contract:** during planning, **write merged blob to ODB** via `git_write_object` → fill `sha_result`. Plan holds only SHAs/modes/path refs — **no requirement to keep multi-MB buffers** after write. Pure unit tests may use a test double or temp repo ODB.

```cpp
struct MergePlanEntry {
    uint32_t path_off;      // into plan path arena
    uint32_t mode_base, mode_ours, mode_theirs, mode_result;
    uint8_t sha_base[20], sha_ours[20], sha_theirs[20], sha_result[20];
    enum Kind : uint8_t { Clean, Conflict, Delete } kind;
    enum ConflictKind : uint8_t {
        None, Content, ModifyDelete, AddAdd, DirectoryFile,
        Binary, Gitlink, CaseClash, Rename*
    } conflict_kind;
};
```

PR for content merge can be disk-light (ODB only); worktree/index apply is later.

### Content merge algorithm

1. Binary detect → conflict stages, worktree **ours**, no markers  
2. Text: `diff(base→ours)` and `diff(base→theirs)` as **regions over base coordinates**; non-overlap apply; identical overlap merge; else conflict  
3. Extract patience **align→regions** from `git_diff.cpp` (real refactor; not DiffLine emission)  
4. Markers git-standard; **EOL match** file dominant ending  
5. Bias wider conflicts on ambiguity  

### Tree walk cases + worktree/index

| Case | Index | Worktree |
|------|-------|----------|
| Clean take | stage 0 result | Write blob (if changed vs current) |
| Content conflict | stages 1/2/3 | Markers (text) |
| Binary both-changed | stages 1/2/3 | Ours, no markers |
| Modify/delete | stages as git (missing stage for deleted side) | **Modified side content, no markers** |
| Add/add | stages 2+3 (no base) | Markers / binary ours |
| **D/F** | See below | See below |
| **Case clash** | See below | See below |
| Gitlink both-changed | stages only | No blob checkout |
| Exact-SHA rename | stage 0 at new path | Rename apply |

### D/F (directory/file) — must be fully specified

“Write blob at same path as directory” is **impossible**.

**v1 specified behavior (document intentional git alignment):**

- The **file** side is recorded in the index at `path` with conflict stages (blob modes/SHAs).
- Paths that exist only under the **directory** side remain as stage-0 entries at `path/child…` **or** are also unmerged per git — **match git’s index shape for a known fixture** (checked-in golden).
- Worktree: if directory exists, write conflicting file content to **`path~HEAD`** / **`path~theirs_label`** (git-style unique names) rather than clobbering the directory; if file should replace empty dir, remove empty directory first.
- **Untracked descendants** under a D/F path: preflight fails if merge would remove/overwrite them; abort must not delete untracked files outside journal.

Golden fixture from real git (checked in, no CLI at test runtime) locks the exact shape.

### Case collision (NTFS)

Ordinary stages for a single path cannot represent `Foo` vs `foo`.

**v1:**

- Detect when two logical paths differ only by case, or worktree open collides.
- Record conflict with **both spellings** in plan (case-clash kind).
- Index: prefer storing stages under one canonical path and stash alternate spelling in journal/MERGE notes, **or** stages for both if filesystem allowed — on Windows typically one.
- Status: one Unmerged row showing both names (`Foo` ↔ `foo`).
- Resolve APIs: pick spelling A or B + content.
- **Intentional difference from clone:** clone may count `case_collisions` and continue; merge **must conflict**, never silent overwrite.

### Renames — conflict matrix (not only clean exact-SHA)

Exact-SHA rename detection in v1, with tests for:

| Scenario | Expected |
|----------|----------|
| Rename clean (both sides agree / one side renames) | Follow git rename apply |
| Rename/modify | Three-way at new path or conflict |
| Rename/delete | Conflict |
| Rename/rename (different targets) | Conflict |
| Rename/add (target exists) | Conflict |

Similarity renames = later if exact-SHA matrix is solid.

---

## Phase 3 — Resolution APIs (existing plumbing insufficient)

Validated gaps in `git_index_add_path`:

- Mode only preserved from **stage 0** → conflict resolve defaults `MODE_FILE`
- Cannot resolve **deletion** (no worktree file)

### New APIs

```cpp
// Take stage 1, 2, or 3 blob+mode as stage 0; clear other stages
bool git_index_resolve_stage(GitRepository* repo, GitIndexFull* index,
                             const char* path, uint8_t stage /*1..3*/);

// Stage worktree bytes with explicit mode (executable/symlink/file)
bool git_index_resolve_content(GitRepository* repo, GitIndexFull* index,
                               const char* path, uint32_t mode,
                               const void* data, size_t size);  // or read worktree + mode arg

// Resolve by deletion (remove all stages; delete worktree file if present)
bool git_index_resolve_delete(GitRepository* repo, GitIndexFull* index,
                              const char* path);
```

Use Ours / Use Theirs = `resolve_stage(2)` / `resolve_stage(3)` (+ worktree write).  
Mark Resolved after edit = `resolve_content` with deliberate mode (from stage 2/3 preference or UI).

### write-tree empty

Allow `entry_count == 0` → write canonical empty tree (`git_write_object(Tree, "", 0)` — already used in tests). Test merge to empty tree.

### Resolution tests

Executable conflict resolve preserves `100755`; symlink/type-change; gitlink; modify/delete accept delete; modify/delete accept modify; empty tree commit.

---

## Phase 4 — Commit / ref transaction

1. Re-read HEAD / branch tip immediately before concluding merge; must equal pre-merge ours (still `ORIG_HEAD` / first parent).
2. **CAS ref update:** write only if current ref == expected old SHA (add `git_ref_update_cas` or expected parameter). Fail if external git moved branch.
3. Index lock held for index write and around conclude as appropriate.
4. **Amend blocked** while `MERGE_HEAD` present.
5. Normal commit with user message; Continue prefills from `MERGE_MSG` but user can edit.
6. Reflog: `logs/HEAD` and `logs/refs/heads/<branch>`.
7. Startup recovery:
   - incomplete apply → Abort-only UI  
   - complete apply + unmerged → normal conflict UI  
   - complete + no unmerged + MERGE_HEAD → ready to Continue  
   - ref already advanced to merge commit but state files remain → clear state (detect tip is descendant with MERGE_HEAD parent match)

---

## Phase 5 — Status & UX

- `GitFileStatus::Unmerged`; sidebar **U** + `Theme::STATUS_CONFLICT`
- Status emits one row per conflicted path (not three stage rows)
- Status bar **third mode**: persistent merge chip; re-eval on refresh **and startup**
- Gates: branch switch / pull disabled; commit merge-aware when ready; incomplete → no Continue
- Palette: `git.merge` (new), `git.mergeContinue`, `git.mergeAbort` + aliases
- Clean success silent; conflicts no fake success MessageBox
- Abort confirm default No

Worker checklist: `JobType` + `WorkerJobType` + `WM_*_COMPLETE` + **new timer ID from `app.h` table**; watcher suppress during apply.

---

## Phase 6 — Diff resolution UX (v1 min)

Use Ours / Theirs / Mark Resolved / resolve delete; show worktree; later band highlight.

---

## Phase 7 — Tests (guarantees-first)

**Checked-in golden fixtures** (no git CLI at test runtime) for markers, modify/delete worktree, D/F index shape.

| Area | Tests |
|------|-------|
| Bases | linear, diamond, criss-cross, >8 parents, octopus timestamps |
| Multi-base | recursive correct **or** `MultipleBasesUnsupported` |
| Apply faults | inject at every boundary; cancel mid-apply |
| Abort | markers gone; merge-added files gone; index = ORIG |
| Continue blocked | incomplete journal |
| Concurrent | ref moved → CAS fail; index lock contention |
| Resolve | stage pick, content+mode, delete, exec, symlink, gitlink |
| Empty tree | write-tree + merge commit |
| D/F + untracked | preflight / no untracked delete |
| Case clash | no silent overwrite |
| Rename matrix | modify/delete/rename/add |
| Memory | large-tree peak measured under budget |
| Restart | pre-existing MERGE_HEAD / incomplete journal |

---

## PR sequencing (split former PR-A)

Former “PR-A” was too large. Correctness-critical slices:

| PR | Scope | Disk apply? |
|----|--------|-------------|
| **PR-1** | Fix/extend commit parent+timestamp parse; `git_merge_bases` paint-down; multi-base set API; tests (>8 parents, octopus times, criss-cross set) | No |
| **PR-2** | Extract line-align regions; pure content merge → ODB blob SHA; binary/EOL markers unit tests | ODB only |
| **PR-3** | Compact trees; three-way plan; exact-SHA renames + rename conflict matrix; D/F + case-clash plan kinds; gitlink | ODB only |
| **PR-4** | Durable write helper; apply transaction (journal, index-first); dedicated abort; fault injection | Yes |
| **PR-5** | Resolution APIs; empty write-tree; merge-aware commit; CAS ref; amend block | Yes |
| **PR-6** | Status Unmerged; sticky bar; startup recovery; gates | UI |
| **PR-7** | Worker + palette + branch menu + watcher suppress | UI |
| **PR-8** | Recursive multi-base (if not in PR-3) **or** wire refuse UX | Engine |
| **PR-9** | Non-FF pull → merge | Product |
| **PR-10** | Cherry-pick on engine + CHERRY_PICK_HEAD | Product |

Hard gates:

- No UI (PR-6/7) without status + incomplete-apply blocking  
- No “git-compatible merge” marketing until multi-base recursive **or** honest refuse  
- No Continue without journal-complete  

---

## Explicit non-goals (first ship)

- Creating octopus merge commits (walking N parents is in scope)
- Squash UI  
- Full submodule recursion  
- Similarity renames (after exact-SHA matrix)  
- Dirty non-overlapping merge (would require `reset --merge` abort semantics)  
- Rebase/bisect  

---

## Key files

| File | Change |
|------|--------|
| `src/git/git_merge.cpp` | New engine + abort + state |
| `src/git/git_objects.cpp` | Parent/timestamp parse fix; durable write |
| `src/git/git_diff.cpp` | Line-align extract |
| `src/git/git_index.cpp` | Unmerged status; resolve APIs |
| `src/git/git_commit.cpp` | Empty write-tree; CAS ref; merge-aware commit path |
| `src/git/git_checkout.cpp` | Force checkout / abort restore support |
| `include/app.h` | Types, APIs, timer, WorkerJobType |
| `src/main.cpp` | Include order |
| `src/platform*.cpp` | Worker, UI, watcher |
| `src/command_registry.cpp` | Commands |
| `test/test_merge*.cpp` | Split by PR if needed |
| `test/fixtures/merge/*` | Golden blobs (no CLI at runtime) |
| `docs/COMMAND_PALETTE_SPEC.md` | `git.merge` |

---

## Success criteria

- Conflicted merge: Abort removes markers and merge-only files; index matches ORIG  
- Crash after index / mid-worktree: Continue blocked; Abort recovers  
- No bogus merge commit from stale clean index  
- Multi-base: recursive correct or explicit unsupported — never silent pick  
- >8-parent history: walk complete or hard error — never truncate  
- Resolve preserves executable mode; supports delete resolution  
- Empty-tree merge works  
- Peak memory on large tree merge within documented budget  
- Goldens match checked-in git outputs for markers / modify-delete / D/F  

## First implementation step

**PR-1 only:** commit walk info (all parents + committer time) + `git_merge_bases` + set API + tests. No tree merge yet.

---

## Review changelog

### From review 1 (prior)

Paint-down base; all-parent intent; qsort flats; theirs_label; untracked preflight; worker timer dual-enum; etc.

### From review 2 (this revision) — validated against code

| Finding | Verdict | Plan change |
|---------|---------|-------------|
| Hard reset abort leaves markers | **Valid** (`git_checkout_tree` SHA skip when trees equal) | Dedicated force-restore abort |
| MERGE_HEAD before index → bogus Continue | **Valid** | Incomplete journal; index-first or journal; Continue gated |
| `write_file_atomic` not durable | **Valid** (delete-before-move, no flush) | Durable primitive for state/index/refs |
| Cap parents at 8 | **Invalid as “all parents”** | Dynamic all parents or hard reject; never silent 8 |
| `git_read_commit` breaks timestamps after 2 parents | **Valid** | Parse parents+timestamps together / fix reader |
| Silent multi-base pick | **Invalid for “git-compatible”** | Set API; recursive or explicit refuse |
| Plan lacks merged content | **Valid** | Write blob to ODB during plan; sha_result |
| Memory ~1GB+ with GitIndexEntry | **Valid** (~4KB path) | Compact trees + changed-path plan + peak budget |
| D/F undefined | **Valid** | Spec index/worktree/`path~` / untracked |
| Case clash as normal stages | **Valid problem** | Dedicated case-clash model |
| Rename matrix incomplete | **Valid** | Full conflict matrix + tests |
| `git_index_add_path` resolve gaps | **Valid** | resolve_stage / content / delete APIs |
| Empty write-tree rejected | **Valid** | Allow empty tree |
| Ref no CAS | **Valid** | `git_ref_update_cas`; re-read HEAD |
| Amend / message / reflog / startup | **Valid gaps** | Specified in Phase 4 |
| PR-A too large | **Valid** | Split PR-1…PR-3 before disk apply |
| Fault injection tests | **Valid** | Required in Phase 7 |

### Paint algorithm wording

Candidate with both flags **remains a base result**; STALE propagates to its **ancestry**, not “delete the candidate.”
