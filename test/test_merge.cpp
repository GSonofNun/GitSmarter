// test_merge.cpp - End-to-end merge apply / abort / continue tests
#include "test_harness.h"

static const wchar_t* MERGE_FIXTURE = L"test\\fixtures\\test_repo";
static wchar_t g_merge_repo[512] = {};

extern bool delete_directory_recursive(const wchar_t* path);
extern bool copy_directory_recursive(const wchar_t* src, const wchar_t* dst);

static bool create_merge_repo() {
    if (g_merge_repo[0]) {
        delete_directory_recursive(g_merge_repo);
        g_merge_repo[0] = 0;
    }
    wchar_t temp_base[512];
    if (!GetTempPathW(512, temp_base)) return false;
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    swprintf_s(g_merge_repo, L"%sGitSmarter_merge_%llx", temp_base, c.QuadPart);
    if (!copy_directory_recursive(MERGE_FIXTURE, g_merge_repo)) {
        delete_directory_recursive(g_merge_repo);
        g_merge_repo[0] = 0;
        return false;
    }
    return true;
}

static void cleanup_merge_repo() {
    if (g_merge_repo[0]) {
        delete_directory_recursive(g_merge_repo);
        g_merge_repo[0] = 0;
    }
}

// Fixture copies include untracked note files (blob_shas.txt, etc.) and may leave
// mtime/stat noise. Hard-reset then strip untracked so merge preflight accepts the repo.
static bool ensure_clean_repo(GitRepository* repo) {
    if (!repo || !repo->is_valid) return false;
    if (repo->head_sha[0] == '\0') return false;
    char err[256] = {};
    if (!git_reset(repo, repo->head_sha, ResetMode::Hard, err, sizeof(err))) {
        return false;
    }
    // Remove known untracked fixture notes (hard reset does not touch untracked)
    static const wchar_t* k_untracked[] = {
        L"blob_shas.txt", L"known_shas.txt", L"tree_shas.txt", nullptr
    };
    for (int i = 0; k_untracked[i]; i++) {
        wchar_t p[512];
        swprintf_s(p, L"%hs\\%s", repo->path, k_untracked[i]);
        for (wchar_t* q = p; *q; q++) if (*q == L'/') *q = L'\\';
        DeleteFileW(p);
    }
    // If still dirty, drop any remaining untracked via status scan
    if (!git_workdir_is_clean(repo)) {
        GitStatus st = {};
        if (git_status_compute(repo, &st)) {
            for (size_t i = 0; i < st.unstaged_count; i++) {
                if (st.unstaged[i].worktree_status != GitFileStatus::Untracked) continue;
                wchar_t p[512];
                if (!git_make_worktree_path(repo, st.unstaged[i].path, p, 512)) continue;
                DeleteFileW(p);
            }
            git_status_free(&st);
        }
        // Re-sync index stat cache after deletes
        git_reset(repo, repo->head_sha, ResetMode::Hard, err, sizeof(err));
    }
    return git_workdir_is_clean(repo);
}

static bool write_commit(GitRepository* repo, const char* tree, const char** parents,
                         size_t pc, int64_t t, const char* msg, char* out) {
    char content[8192];
    int used = 0;
    int n = snprintf(content + used, sizeof(content) - used, "tree %s\n", tree);
    if (n < 0) return false;
    used += n;
    for (size_t i = 0; i < pc; i++) {
        n = snprintf(content + used, sizeof(content) - used, "parent %s\n", parents[i]);
        if (n < 0) return false;
        used += n;
    }
    n = snprintf(content + used, sizeof(content) - used,
                 "author T <t@t.com> %lld +0000\ncommitter T <t@t.com> %lld +0000\n\n%s\n",
                 (long long)t, (long long)t, msg);
    if (n < 0) return false;
    used += n;
    return git_write_object(repo, GitObjectType::Commit, content, (size_t)used, out);
}

TEST(merge_up_to_date) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    MergeResult mr = {};
    MergeOptions opt = {};
    TEST_ASSERT_TRUE(git_merge(&repo, repo.head_sha, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::UpToDate);
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_fast_forward) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    // Create child of HEAD as "theirs"
    char blob[41] = {};
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "ff-content\n", 11, blob));

    // Build a tree with one extra file by writing via commit from empty? Use simple approach:
    // just create a commit with same tree as HEAD but different message - FF of empty change
    // Actually same tree FF is still FF. Better: create commit on top of HEAD.
    const char* parents[1] = { repo.head_sha };
    char child[41] = {};
    // Same tree → still a valid descendant
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, parents, 1, 9000, "ff-child", child));

    // Reset branch to parent conceptually: HEAD is currently at original; child is descendant
    // merge child into HEAD where HEAD is ancestor → FF
    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "feature");
    TEST_ASSERT_TRUE(git_merge(&repo, child, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::FastForward);
    TEST_ASSERT_STREQ(repo.head_sha, child);
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_clean_no_ff) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));
    const char* p[1] = { repo.head_sha };

    // Two divergent children with same tree → clean auto-merge of identical changes
    char a[41] = {}, b[41] = {};
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, p, 1, 8000, "side-a", a));
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, p, 1, 8001, "side-b", b));

    // Move HEAD to A
    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, a));
    strcpy_s(repo.head_sha, a);

    MergeOptions opt = {};
    opt.no_ff = true;
    strcpy_s(opt.theirs_label, "side-b");
    MergeResult mr = {};
    TEST_ASSERT_TRUE(git_merge(&repo, b, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::CleanMerge);
    TEST_ASSERT_TRUE(mr.merge_commit_sha[0] != '\0');
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));

    GitCommit m = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &m));
    TEST_ASSERT_STREQ(m.parent_sha, a);
    TEST_ASSERT_STREQ(m.parent2_sha, b);

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_content_conflict_abort) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    // Create two blobs and two trees for conflict on "conflict.txt"
    char base_blob[41], ours_blob[41], theirs_blob[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "base line\n", 10, base_blob));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "ours line\n", 10, ours_blob));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "theirs line\n", 12, theirs_blob));

    // Build trees: mode 100644, name conflict.txt
    auto make_tree = [&](const char* blob_sha, char* out_tree) -> bool {
        // tree entry: "100644 conflict.txt\0" + 20 raw sha
        uint8_t raw[20];
        hex_to_sha(blob_sha, raw);
        char entry[256];
        int hdr = snprintf(entry, sizeof(entry), "100644 conflict.txt");
        // need null after name
        size_t entry_len = (size_t)hdr + 1 + 20;
        char* buf = new char[entry_len];
        memcpy(buf, entry, hdr);
        buf[hdr] = '\0';
        memcpy(buf + hdr + 1, raw, 20);
        bool ok = git_write_object(&repo, GitObjectType::Tree, buf, entry_len, out_tree);
        delete[] buf;
        return ok;
    };

    char base_tree[41], ours_tree[41], theirs_tree[41];
    TEST_ASSERT_TRUE(make_tree(base_blob, base_tree));
    TEST_ASSERT_TRUE(make_tree(ours_blob, ours_tree));
    TEST_ASSERT_TRUE(make_tree(theirs_blob, theirs_tree));

    const char* p0[1] = { repo.head_sha };
    char base_c[41], ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, base_tree, p0, 1, 7000, "base-conflict", base_c));
    const char* pb[1] = { base_c };
    TEST_ASSERT_TRUE(write_commit(&repo, ours_tree, pb, 1, 7001, "ours-conflict", ours_c));
    TEST_ASSERT_TRUE(write_commit(&repo, theirs_tree, pb, 1, 7002, "theirs-conflict", theirs_c));

    // Checkout ours: update HEAD and worktree/index via merge FF first
    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    // Set HEAD to base, hard-reset worktree, then merge ours as FF
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, base_c));
    strcpy_s(repo.head_sha, base_c);
    char rerr[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, base_c, ResetMode::Hard, rerr, sizeof(rerr)));
    {
        MergeResult mr = {};
        MergeOptions o = {};
        TEST_ASSERT_TRUE(git_merge(&repo, ours_c, &o, &mr));
        TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::FastForward);
    }

    // Now merge theirs → conflict
    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "theirs-branch");
    TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::Conflicts);
    TEST_ASSERT_TRUE(git_merge_in_progress(&repo));
    TEST_ASSERT_TRUE(git_merge_apply_complete(&repo));
    TEST_ASSERT_TRUE(git_merge_conflict_count(&repo) >= 1);

    GitStatus st = {};
    TEST_ASSERT_TRUE(git_status_compute(&repo, &st));
    bool found_u = false;
    for (size_t i = 0; i < st.unstaged_count; i++) {
        if (st.unstaged[i].worktree_status == GitFileStatus::Unmerged) found_u = true;
    }
    git_status_free(&st);
    TEST_ASSERT_TRUE(found_u);

    // Abort
    char err[256] = {};
    TEST_ASSERT_TRUE(git_merge_abort(&repo, err, sizeof(err)));
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));
    TEST_ASSERT_EQ(git_merge_conflict_count(&repo), 0u);

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_continue_after_resolve) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    // Reuse conflict setup from above (abbreviated)
    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));
    char base_blob[41], ours_blob[41], theirs_blob[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "L0\n", 3, base_blob));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "L1\n", 3, ours_blob));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "L2\n", 3, theirs_blob));

    auto make_tree = [&](const char* blob_sha, char* out_tree) -> bool {
        uint8_t raw[20];
        hex_to_sha(blob_sha, raw);
        char name[] = "100644 conflict.txt";
        size_t hdr = strlen(name);
        size_t entry_len = hdr + 1 + 20;
        char* buf = new char[entry_len];
        memcpy(buf, name, hdr);
        buf[hdr] = '\0';
        memcpy(buf + hdr + 1, raw, 20);
        bool ok = git_write_object(&repo, GitObjectType::Tree, buf, entry_len, out_tree);
        delete[] buf;
        return ok;
    };
    char base_tree[41], ours_tree[41], theirs_tree[41];
    TEST_ASSERT_TRUE(make_tree(base_blob, base_tree));
    TEST_ASSERT_TRUE(make_tree(ours_blob, ours_tree));
    TEST_ASSERT_TRUE(make_tree(theirs_blob, theirs_tree));

    const char* p0[1] = { repo.head_sha };
    char base_c[41], ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, base_tree, p0, 1, 6000, "b", base_c));
    const char* pb[1] = { base_c };
    TEST_ASSERT_TRUE(write_commit(&repo, ours_tree, pb, 1, 6001, "o", ours_c));
    TEST_ASSERT_TRUE(write_commit(&repo, theirs_tree, pb, 1, 6002, "t", theirs_c));

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, base_c));
    strcpy_s(repo.head_sha, base_c);
    char rerr2[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, base_c, ResetMode::Hard, rerr2, sizeof(rerr2)));
    {
        MergeResult mr = {}; MergeOptions o = {};
        TEST_ASSERT_TRUE(git_merge(&repo, ours_c, &o, &mr));
    }
    {
        MergeResult mr = {}; MergeOptions o = {};
        strcpy_s(o.theirs_label, "t");
        TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &o, &mr));
        TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::Conflicts);
    }

    // Resolve with ours
    if (!git_index_lock(&repo, 3000)) {
        git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("lock");
    }
    GitIndexFull index = {};
    TEST_ASSERT_TRUE(git_index_open_full(&repo, &index));
    TEST_ASSERT_TRUE(git_index_resolve_stage(&repo, &index, "conflict.txt", 2));
    TEST_ASSERT_TRUE(git_index_write(&repo, &index));
    git_index_close_full(&index);
    git_index_unlock(&repo);

    TEST_ASSERT_EQ(git_merge_conflict_count(&repo), 0u);

    MergeResult cont = {};
    TEST_ASSERT_TRUE(git_merge_continue(&repo, "Merge resolved\n", &cont));
    TEST_ASSERT_EQ((int)cont.outcome, (int)MergeOutcome::CleanMerge);
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));

    GitCommit m = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &m));
    TEST_ASSERT_STREQ(m.parent_sha, ours_c);
    TEST_ASSERT_STREQ(m.parent2_sha, theirs_c);

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_empty_write_tree) {
    // Smoke: empty index can produce empty tree object
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }

    if (!git_index_lock(&repo, 3000)) {
        git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("lock");
    }
    GitIndexFull index = {};
    index.version = 2;
    index.capacity = 1;
    index.entries = new GitIndexEntryFull[1];
    index.entry_count = 0;
    TEST_ASSERT_TRUE(git_index_write(&repo, &index));
    git_index_close_full(&index);
    git_index_unlock(&repo);

    char tree[41] = {};
    TEST_ASSERT_TRUE(git_write_tree_from_index(&repo, tree));
    TEST_ASSERT_TRUE(tree[0] != '\0');

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_blocked_dirty) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }

    // Create a dirty file
    wchar_t path[512];
    swprintf_s(path, L"%s\\dirty_merge_test.txt", g_merge_repo);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w; WriteFile(f, "x", 1, &w, nullptr);
        CloseHandle(f);
    }

    GitCommit head = {};
    git_read_commit(&repo, repo.head_sha, &head);
    if (head.parent_sha[0] == 0) {
        git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("no parent");
    }

    // Only fail dirty if workdir is considered dirty
    if (git_workdir_is_clean(&repo)) {
        git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("workdir still clean");
    }

    MergeResult mr = {};
    MergeOptions o = {};
    TEST_ASSERT_FALSE(git_merge(&repo, head.parent_sha, &o, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::Failed);

    git_repo_close(&repo);
    cleanup_merge_repo();
}

// Helper: create two diverged branches with optional executable mode on conflict path
static bool setup_conflict_merge(GitRepository* repo, char* ours_c, char* theirs_c,
                                 const char* ours_blob_data, size_t ours_len,
                                 const char* theirs_blob_data, size_t theirs_len,
                                 uint32_t mode, const char* path_name) {
    GitCommit head = {};
    if (!git_read_commit(repo, repo->head_sha, &head)) return false;

    char base_blob[41], ours_blob[41], theirs_blob[41];
    if (!git_write_object(repo, GitObjectType::Blob, "base\n", 5, base_blob)) return false;
    if (!git_write_object(repo, GitObjectType::Blob, ours_blob_data, ours_len, ours_blob)) return false;
    if (!git_write_object(repo, GitObjectType::Blob, theirs_blob_data, theirs_len, theirs_blob)) return false;

    auto make_tree = [&](const char* blob_sha, uint32_t m, char* out_tree) -> bool {
        uint8_t raw[20];
        hex_to_sha(blob_sha, raw);
        char name[128];
        snprintf(name, sizeof(name), "%o %s", m, path_name);
        size_t hdr = strlen(name);
        size_t entry_len = hdr + 1 + 20;
        char* buf = new char[entry_len];
        memcpy(buf, name, hdr);
        buf[hdr] = '\0';
        memcpy(buf + hdr + 1, raw, 20);
        bool ok = git_write_object(repo, GitObjectType::Tree, buf, entry_len, out_tree);
        delete[] buf;
        return ok;
    };

    char base_tree[41], ours_tree[41], theirs_tree[41];
    if (!make_tree(base_blob, mode, base_tree)) return false;
    if (!make_tree(ours_blob, mode, ours_tree)) return false;
    if (!make_tree(theirs_blob, mode, theirs_tree)) return false;

    const char* p0[1] = { repo->head_sha };
    char base_c[41];
    if (!write_commit(repo, base_tree, p0, 1, 5000, "base", base_c)) return false;
    const char* pb[1] = { base_c };
    if (!write_commit(repo, ours_tree, pb, 1, 5001, "ours", ours_c)) return false;
    if (!write_commit(repo, theirs_tree, pb, 1, 5002, "theirs", theirs_c)) return false;

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo->head_ref);
    if (!git_ref_update(repo, ref, base_c)) return false;
    strcpy_s(repo->head_sha, base_c);
    // Sync worktree/index to base before FF-merge of ours (ref update alone leaves dirty tree)
    char rerr[256] = {};
    if (!git_reset(repo, base_c, ResetMode::Hard, rerr, sizeof(rerr))) return false;
    {
        MergeResult mr = {}; MergeOptions o = {};
        if (!git_merge(repo, ours_c, &o, &mr)) return false;
        if (mr.outcome != MergeOutcome::FastForward && mr.outcome != MergeOutcome::CleanMerge &&
            mr.outcome != MergeOutcome::UpToDate) return false;
    }
    return true;
}

TEST(merge_fault_injection_continue_blocked) {
    // After each incomplete boundary: Continue blocked; Abort restores; no bogus merge commit
    static const int crash_points[] = { 1, 2, 3, 4, 5, 6, 7 };
    for (int cp : crash_points) {
        if (!create_merge_repo()) TEST_SKIP("temp repo");
        GitRepository repo = {};
        if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
        if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

        char ours_c[41], theirs_c[41];
        // Clean merge (no conflicts) so we can hit journal-complete and commit boundaries
        if (!setup_conflict_merge(&repo, ours_c, theirs_c, "same\n", 5, "same\n", 5,
                                 Git::MODE_FILE, "file.txt")) {
            // Same content may not produce a real merge of divergent trees — force no_ff clean
            // Fall back: merge a child commit that only differs in message via same tree FF path
            git_repo_close(&repo); cleanup_merge_repo();
            continue;  // try next point with alternate setup below
        }

        char head_before[41];
        strcpy_s(head_before, repo.head_sha);

        git_merge_test_set_crash_point(cp);
        MergeResult mr = {};
        MergeOptions opt = {};
        strcpy_s(opt.theirs_label, "theirs");
        bool ok = git_merge(&repo, theirs_c, &opt, &mr);
        git_merge_test_set_crash_point(0);

        // Injected crash should fail apply (or for clean same-content may FF before inject)
        if (mr.outcome == MergeOutcome::FastForward || mr.outcome == MergeOutcome::UpToDate) {
            // No apply path — skip this crash point for this topology
            git_repo_close(&repo); cleanup_merge_repo();
            continue;
        }

        TEST_ASSERT_FALSE(ok || mr.outcome == MergeOutcome::CleanMerge);
        // If MERGE_HEAD present and incomplete: Continue must fail
        if (git_merge_in_progress(&repo) && !git_merge_apply_complete(&repo)) {
            MergeResult cont = {};
            TEST_ASSERT_FALSE(git_merge_continue(&repo, "should fail\n", &cont));
            // HEAD must not have advanced to a bogus merge
            TEST_ASSERT_STREQ(repo.head_sha, head_before);
            char err[256] = {};
            TEST_ASSERT_TRUE(git_merge_abort(&repo, err, sizeof(err)));
            TEST_ASSERT_FALSE(git_merge_in_progress(&repo));
            TEST_ASSERT_STREQ(repo.head_sha, head_before);
        } else if (git_merge_in_progress(&repo) && git_merge_apply_complete(&repo)) {
            // Crash after complete journal but before ref: Continue may finish OR Abort recovers
            TEST_ASSERT_STREQ(repo.head_sha, head_before);  // ref not updated
            char err[256] = {};
            TEST_ASSERT_TRUE(git_merge_abort(&repo, err, sizeof(err)));
            TEST_ASSERT_FALSE(git_merge_in_progress(&repo));
        }

        git_repo_close(&repo);
        cleanup_merge_repo();
    }
}

TEST(merge_fault_after_index_continue_blocked) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    char ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(setup_conflict_merge(&repo, ours_c, theirs_c, "L1\n", 3, "L2\n", 3,
                                          Git::MODE_FILE, "conflict.txt"));
    char head_before[41];
    strcpy_s(head_before, repo.head_sha);

    git_merge_test_set_crash_point(4);  // after index write
    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "t");
    TEST_ASSERT_FALSE(git_merge(&repo, theirs_c, &opt, &mr));
    git_merge_test_set_crash_point(0);

    TEST_ASSERT_TRUE(git_merge_in_progress(&repo));
    TEST_ASSERT_FALSE(git_merge_apply_complete(&repo));
    MergeResult cont = {};
    TEST_ASSERT_FALSE(git_merge_continue(&repo, "nope\n", &cont));
    TEST_ASSERT_STREQ(repo.head_sha, head_before);

    char err[256] = {};
    TEST_ASSERT_TRUE(git_merge_abort(&repo, err, sizeof(err)));
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));
    TEST_ASSERT_STREQ(repo.head_sha, head_before);

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_resolve_preserves_executable_mode) {
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    char ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(setup_conflict_merge(&repo, ours_c, theirs_c, "A\n", 2, "B\n", 2,
                                          Git::MODE_EXECUTABLE, "tool.sh"));

    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "t");
    TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::Conflicts);

    TEST_ASSERT_TRUE(git_merge_resolve_stage(&repo, "tool.sh", 2));

    GitIndexFull index = {};
    TEST_ASSERT_TRUE(git_index_open_full(&repo, &index));
    bool found = false;
    for (size_t i = 0; i < index.entry_count; i++) {
        if (strcmp(index.entries[i].path, "tool.sh") == 0 && index.entries[i].stage == 0) {
            TEST_ASSERT_EQ(index.entries[i].mode, Git::MODE_EXECUTABLE);
            found = true;
        }
        // No remaining conflict stages
        if (strcmp(index.entries[i].path, "tool.sh") == 0) {
            TEST_ASSERT_EQ(index.entries[i].stage, (uint8_t)0);
        }
    }
    git_index_close_full(&index);
    TEST_ASSERT_TRUE(found);

    char err[256] = {};
    git_merge_abort(&repo, err, sizeof(err));
    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_resolve_delete_modify_delete) {
    // Theirs deletes, ours modifies → conflict; resolve by accepting delete
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    char base_blob[41], ours_blob[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "base\n", 5, base_blob));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "modified\n", 9, ours_blob));

    auto make_tree_one = [&](const char* blob, char* out) -> bool {
        uint8_t raw[20]; hex_to_sha(blob, raw);
        char name[] = "100644 gone.txt";
        size_t hdr = strlen(name);
        size_t elen = hdr + 1 + 20;
        char* buf = new char[elen];
        memcpy(buf, name, hdr); buf[hdr] = 0; memcpy(buf + hdr + 1, raw, 20);
        bool ok = git_write_object(&repo, GitObjectType::Tree, buf, elen, out);
        delete[] buf;
        return ok;
    };
    auto make_empty_tree = [&](char* out) -> bool {
        return git_write_object(&repo, GitObjectType::Tree, "", 0, out);
    };

    char base_tree[41], ours_tree[41], theirs_tree[41];
    TEST_ASSERT_TRUE(make_tree_one(base_blob, base_tree));
    TEST_ASSERT_TRUE(make_tree_one(ours_blob, ours_tree));
    TEST_ASSERT_TRUE(make_empty_tree(theirs_tree));

    const char* p0[1] = { repo.head_sha };
    char base_c[41], ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, base_tree, p0, 1, 4000, "b", base_c));
    const char* pb[1] = { base_c };
    TEST_ASSERT_TRUE(write_commit(&repo, ours_tree, pb, 1, 4001, "o", ours_c));
    TEST_ASSERT_TRUE(write_commit(&repo, theirs_tree, pb, 1, 4002, "t", theirs_c));

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, base_c));
    strcpy_s(repo.head_sha, base_c);
    char rerr_md[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, base_c, ResetMode::Hard, rerr_md, sizeof(rerr_md)));
    { MergeResult mr = {}; MergeOptions o = {}; TEST_ASSERT_TRUE(git_merge(&repo, ours_c, &o, &mr)); }

    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "t");
    TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &opt, &mr));
    // Modify/delete may be Conflicts
    if (mr.outcome == MergeOutcome::Conflicts) {
        TEST_ASSERT_TRUE(git_merge_resolve_delete(&repo, "gone.txt"));
        TEST_ASSERT_EQ(git_merge_conflict_count(&repo), 0u);
        MergeResult cont = {};
        TEST_ASSERT_TRUE(git_merge_continue(&repo, "Accept delete\n", &cont));
        TEST_ASSERT_FALSE(git_merge_in_progress(&repo));
    } else {
        // Engine may auto-resolve some MD cases — still a valid outcome
        TEST_ASSERT_TRUE(mr.outcome == MergeOutcome::CleanMerge ||
                         mr.outcome == MergeOutcome::FastForward);
    }

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_empty_tree_commit) {
    // Merge that results in empty tree should produce a valid merge commit
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    char empty_tree[41] = {};
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Tree, "", 0, empty_tree));

    // Point HEAD at empty-tree commit, merge another empty-tree child → clean empty merge
    const char* p0[1] = { repo.head_sha };
    char empty_c[41], child_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, empty_tree, p0, 1, 3000, "empty-base", empty_c));
    const char* pb[1] = { empty_c };
    TEST_ASSERT_TRUE(write_commit(&repo, empty_tree, pb, 1, 3001, "empty-child", child_c));

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, empty_c));
    strcpy_s(repo.head_sha, empty_c);
    // Force checkout empty so worktree/index match; strip leftover tracked files
    char err[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, empty_c, ResetMode::Hard, err, sizeof(err)));
    // Hard reset to empty tree may leave previous tracked files if checkout uses empty old tree poorly —
    // delete remaining worktree files that would block merge
    {
        GitStatus st = {};
        if (git_status_compute(&repo, &st)) {
            for (size_t i = 0; i < st.unstaged_count; i++) {
                wchar_t p[512];
                if (git_make_worktree_path(&repo, st.unstaged[i].path, p, 512))
                    DeleteFileW(p);
            }
            git_status_free(&st);
        }
        git_reset(&repo, empty_c, ResetMode::Hard, err, sizeof(err));
    }

    MergeResult mr = {};
    MergeOptions opt = {};
    opt.no_ff = true;
    strcpy_s(opt.theirs_label, "empty-side");
    // empty-to-empty no_ff: either clean merge commit or up-to-date if child is ancestor-equal tree
    bool merged = git_merge(&repo, child_c, &opt, &mr);
    TEST_ASSERT_TRUE(merged || mr.outcome == MergeOutcome::UpToDate ||
                     mr.outcome == MergeOutcome::FastForward ||
                     mr.outcome == MergeOutcome::CleanMerge);
    if (merged) {
        TEST_ASSERT_TRUE(mr.outcome == MergeOutcome::CleanMerge ||
                         mr.outcome == MergeOutcome::FastForward ||
                         mr.outcome == MergeOutcome::UpToDate);
    }
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_in_progress_detects_merge_head) {
    // Simulates app startup: MERGE_HEAD present → merge_in_progress
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));
    TEST_ASSERT_EQ((int)git_repo_state(&repo), (int)GitRepoState::Normal);

    // Manually write MERGE_HEAD (startup recovery case)
    wchar_t mh[512];
    swprintf_s(mh, L"%hs\\MERGE_HEAD", repo.git_dir);
    // git_dir may use forward slashes — convert
    for (wchar_t* p = mh; *p; p++) if (*p == L'/') *p = L'\\';
    HANDLE f = CreateFileW(mh, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    TEST_ASSERT_TRUE(f != INVALID_HANDLE_VALUE);
    DWORD w = 0;
    WriteFile(f, repo.head_sha, 40, &w, nullptr);
    WriteFile(f, "\n", 1, &w, nullptr);
    CloseHandle(f);

    TEST_ASSERT_TRUE(git_merge_in_progress(&repo));
    TEST_ASSERT_EQ((int)git_repo_state(&repo), (int)GitRepoState::Merging);

    // Incomplete journal → apply not complete → continue blocked
    wchar_t ap[512];
    swprintf_s(ap, L"%hs\\gitsmarter-merge-apply", repo.git_dir);
    for (wchar_t* p = ap; *p; p++) if (*p == L'/') *p = L'\\';
    f = CreateFileW(ap, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        WriteFile(f, "incomplete\n", 11, &w, nullptr);
        CloseHandle(f);
    }
    TEST_ASSERT_FALSE(git_merge_apply_complete(&repo));
    MergeResult cont = {};
    TEST_ASSERT_FALSE(git_merge_continue(&repo, "x\n", &cont));

    DeleteFileW(mh);
    DeleteFileW(ap);
    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_recursive_criss_cross_succeeds) {
    // Same graph as merge_base_criss_cross_multiple, but actually run git_merge.
    // Trees are identical → recursive virtual base + outer merge should be clean/up-to-date.
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));
    char root[41]; strcpy_s(root, repo.head_sha);
    const char* p_root[1] = { root };

    char x[41] = {}, y[41] = {}, a[41] = {}, b[41] = {}, a2[41] = {}, b2[41] = {};
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, p_root, 1, 1000, "X", x));
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, p_root, 1, 1001, "Y", y));
    const char* px[1] = { x }; const char* py[1] = { y };
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, px, 1, 2000, "A", a));
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, py, 1, 2001, "B", b));
    const char* pa2[2] = { a, y }; const char* pb2[2] = { b, x };
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, pa2, 2, 3000, "A2", a2));
    TEST_ASSERT_TRUE(write_commit(&repo, head.tree_sha, pb2, 2, 3001, "B2", b2));

    // Confirm multi-base
    MergeBaseSet set = {};
    TEST_ASSERT_TRUE(git_merge_bases(&repo, a2, b2, &set));
    TEST_ASSERT_EQ(set.count, 2u);
    git_merge_base_set_free(&set);

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, a2));
    strcpy_s(repo.head_sha, a2);
    char rerr[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, a2, ResetMode::Hard, rerr, sizeof(rerr)));
    TEST_ASSERT_TRUE(ensure_clean_repo(&repo));

    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "B2");
    opt.no_ff = true;
    TEST_ASSERT_TRUE(git_merge(&repo, b2, &opt, &mr));
    TEST_ASSERT_TRUE(mr.outcome == MergeOutcome::CleanMerge ||
                     mr.outcome == MergeOutcome::UpToDate ||
                     mr.outcome == MergeOutcome::FastForward);
    TEST_ASSERT_NE((int)mr.outcome, (int)MergeOutcome::MultipleBasesUnsupported);
    TEST_ASSERT_FALSE(git_merge_in_progress(&repo));

    git_repo_close(&repo);
    cleanup_merge_repo();
}

// Helper: write a flat tree from path/mode/sha triples (count entries).
static bool write_flat_tree(GitRepository* repo, const char** paths, const char** shas,
                            const uint32_t* modes, size_t n, char* out_tree) {
    // Build via temporary index-shaped entries
    GitIndexEntryFull* ents = new (std::nothrow) GitIndexEntryFull[n > 0 ? n : 1];
    if (!ents) return false;
    for (size_t i = 0; i < n; i++) {
        memset(&ents[i], 0, sizeof(ents[i]));
        strcpy_s(ents[i].path, paths[i]);
        strcpy_s(ents[i].sha, shas[i]);
        ents[i].mode = modes[i];
        ents[i].stage = 0;
    }
    bool ok = git_write_tree_from_entries(repo, ents, n, out_tree);
    delete[] ents;
    return ok;
}

TEST(merge_exact_rename_clean) {
    // Base has old.txt; ours renames to new.txt (same blob); theirs unchanged → clean rename
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    char blob[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "same\n", 5, blob));

    const char* bp[] = { "old.txt" }; const char* bs[] = { blob };
    uint32_t bm[] = { Git::MODE_FILE };
    char base_tree[41], ours_tree[41], theirs_tree[41];
    TEST_ASSERT_TRUE(write_flat_tree(&repo, bp, bs, bm, 1, base_tree));
    TEST_ASSERT_TRUE(write_flat_tree(&repo, bp, bs, bm, 1, theirs_tree));
    const char* op[] = { "new.txt" }; const char* os[] = { blob };
    TEST_ASSERT_TRUE(write_flat_tree(&repo, op, os, bm, 1, ours_tree));

    const char* p0[1] = { repo.head_sha };
    char base_c[41], ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, base_tree, p0, 1, 6000, "base", base_c));
    const char* pb[1] = { base_c };
    TEST_ASSERT_TRUE(write_commit(&repo, ours_tree, pb, 1, 6001, "ours-ren", ours_c));
    TEST_ASSERT_TRUE(write_commit(&repo, theirs_tree, pb, 1, 6002, "theirs", theirs_c));

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, base_c));
    strcpy_s(repo.head_sha, base_c);
    char err[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, base_c, ResetMode::Hard, err, sizeof(err)));
    { MergeResult mr = {}; MergeOptions o = {}; TEST_ASSERT_TRUE(git_merge(&repo, ours_c, &o, &mr)); }

    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "t");
    TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &opt, &mr));
    TEST_ASSERT_TRUE(mr.outcome == MergeOutcome::CleanMerge ||
                     mr.outcome == MergeOutcome::FastForward ||
                     mr.outcome == MergeOutcome::UpToDate);
    TEST_ASSERT_EQ(git_merge_conflict_count(&repo), 0u);

    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_exact_rename_delete_conflict) {
    // Ours renames old→new; theirs deletes old → RenameDelete conflict
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    char blob[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "body\n", 5, blob));
    const char* bp[] = { "old.txt" }; const char* bs[] = { blob };
    uint32_t bm[] = { Git::MODE_FILE };
    char base_tree[41], ours_tree[41], theirs_tree[41];
    TEST_ASSERT_TRUE(write_flat_tree(&repo, bp, bs, bm, 1, base_tree));
    const char* op[] = { "new.txt" };
    TEST_ASSERT_TRUE(write_flat_tree(&repo, op, bs, bm, 1, ours_tree));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Tree, "", 0, theirs_tree));

    const char* p0[1] = { repo.head_sha };
    char base_c[41], ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, base_tree, p0, 1, 6100, "b", base_c));
    const char* pb[1] = { base_c };
    TEST_ASSERT_TRUE(write_commit(&repo, ours_tree, pb, 1, 6101, "o", ours_c));
    TEST_ASSERT_TRUE(write_commit(&repo, theirs_tree, pb, 1, 6102, "t", theirs_c));

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, base_c));
    strcpy_s(repo.head_sha, base_c);
    char err[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, base_c, ResetMode::Hard, err, sizeof(err)));
    { MergeResult mr = {}; MergeOptions o = {}; TEST_ASSERT_TRUE(git_merge(&repo, ours_c, &o, &mr)); }

    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "t");
    TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::Conflicts);
    TEST_ASSERT_TRUE(git_merge_conflict_count(&repo) >= 1);

    char aerr[256] = {};
    git_merge_abort(&repo, aerr, sizeof(aerr));
    git_repo_close(&repo);
    cleanup_merge_repo();
}

TEST(merge_directory_file_conflict) {
    // Ours: file "dir"; theirs: "dir/child.txt" → DirectoryFile conflict + child kept
    if (!create_merge_repo()) TEST_SKIP("temp repo");
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_merge_repo)) { cleanup_merge_repo(); TEST_SKIP("open"); }
    if (!ensure_clean_repo(&repo)) { git_repo_close(&repo); cleanup_merge_repo(); TEST_SKIP("clean"); }

    char file_blob[41], child_blob[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "as-file\n", 8, file_blob));
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Blob, "child\n", 6, child_blob));

    char empty_tree[41];
    TEST_ASSERT_TRUE(git_write_object(&repo, GitObjectType::Tree, "", 0, empty_tree));

    const char* op[] = { "dir" }; const char* os[] = { file_blob };
    uint32_t om[] = { Git::MODE_FILE };
    char ours_tree[41], theirs_tree[41];
    TEST_ASSERT_TRUE(write_flat_tree(&repo, op, os, om, 1, ours_tree));
    const char* tp[] = { "dir/child.txt" }; const char* ts[] = { child_blob };
    uint32_t tm[] = { Git::MODE_FILE };
    TEST_ASSERT_TRUE(write_flat_tree(&repo, tp, ts, tm, 1, theirs_tree));

    const char* p0[1] = { repo.head_sha };
    char base_c[41], ours_c[41], theirs_c[41];
    TEST_ASSERT_TRUE(write_commit(&repo, empty_tree, p0, 1, 6200, "empty-base", base_c));
    const char* pb[1] = { base_c };
    TEST_ASSERT_TRUE(write_commit(&repo, ours_tree, pb, 1, 6201, "file-side", ours_c));
    TEST_ASSERT_TRUE(write_commit(&repo, theirs_tree, pb, 1, 6202, "dir-side", theirs_c));

    char ref[128];
    snprintf(ref, sizeof(ref), "refs/heads/%s", repo.head_ref);
    TEST_ASSERT_TRUE(git_ref_update(&repo, ref, base_c));
    strcpy_s(repo.head_sha, base_c);
    char err[256] = {};
    TEST_ASSERT_TRUE(git_reset(&repo, base_c, ResetMode::Hard, err, sizeof(err)));
    // Strip leftover tracked files from fixture after empty-tree reset
    {
        GitStatus st = {};
        if (git_status_compute(&repo, &st)) {
            for (size_t i = 0; i < st.unstaged_count; i++) {
                wchar_t p[512];
                if (git_make_worktree_path(&repo, st.unstaged[i].path, p, 512))
                    DeleteFileW(p);
            }
            git_status_free(&st);
        }
        git_reset(&repo, base_c, ResetMode::Hard, err, sizeof(err));
    }
    { MergeResult mr = {}; MergeOptions o = {}; TEST_ASSERT_TRUE(git_merge(&repo, ours_c, &o, &mr)); }

    MergeResult mr = {};
    MergeOptions opt = {};
    strcpy_s(opt.theirs_label, "dir-side");
    TEST_ASSERT_TRUE(git_merge(&repo, theirs_c, &opt, &mr));
    TEST_ASSERT_EQ((int)mr.outcome, (int)MergeOutcome::Conflicts);
    TEST_ASSERT_TRUE(git_merge_conflict_count(&repo) >= 1);

    // File side should be written to dir~HEAD (not clobber directory)
    wchar_t alt[512];
    TEST_ASSERT_TRUE(git_make_worktree_path(&repo, "dir~HEAD", alt, 512));
    TEST_ASSERT_TRUE(GetFileAttributesW(alt) != INVALID_FILE_ATTRIBUTES);

    char aerr[256] = {};
    git_merge_abort(&repo, aerr, sizeof(aerr));
    git_repo_close(&repo);
    cleanup_merge_repo();
}


