// test_merge_base.cpp - Merge-base (paint-down-to-common) tests
// Builds synthetic commit graphs with git_write_object (no system git).
#include "test_harness.h"

// Path to fixture repository (source for copies)
static const wchar_t* MERGE_BASE_FIXTURE_PATH = L"test\\fixtures\\test_repo";

static wchar_t g_mb_test_repo[512] = {};

extern bool delete_directory_recursive(const wchar_t* path);
extern bool copy_directory_recursive(const wchar_t* src, const wchar_t* dst);

static bool create_mb_test_repo() {
    if (g_mb_test_repo[0] != L'\0') {
        delete_directory_recursive(g_mb_test_repo);
        g_mb_test_repo[0] = L'\0';
    }

    wchar_t temp_base[512];
    DWORD len = GetTempPathW(512, temp_base);
    if (len == 0 || len >= 512) return false;

    wchar_t temp_path[512];
    wcscpy_s(temp_path, temp_base);
    wcscat_s(temp_path, L"GitSmarter_merge_base_");

    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    wchar_t suffix[32];
    swprintf_s(suffix, L"%llx", counter.QuadPart);
    wcscat_s(temp_path, suffix);

    if (!copy_directory_recursive(MERGE_BASE_FIXTURE_PATH, temp_path)) {
        delete_directory_recursive(temp_path);
        return false;
    }

    wcscpy_s(g_mb_test_repo, temp_path);
    return true;
}

static void cleanup_mb_test_repo() {
    if (g_mb_test_repo[0] != L'\0') {
        delete_directory_recursive(g_mb_test_repo);
        g_mb_test_repo[0] = L'\0';
    }
}

// Write a commit object with explicit parents and committer timestamp.
// parent_shas may be null if parent_count == 0.
static bool write_commit_with_parents(GitRepository* repo,
                                      const char* tree_sha,
                                      const char** parent_shas, size_t parent_count,
                                      int64_t committer_time,
                                      const char* message,
                                      char* out_sha) {
    if (!repo || !tree_sha || !message || !out_sha) return false;
    if (parent_count > 0 && !parent_shas) return false;

    // Large enough for many parent lines (tests use up to ~12)
    char content[8192];
    int used = 0;
    int n = snprintf(content + used, sizeof(content) - used, "tree %s\n", tree_sha);
    if (n < 0 || used + n >= (int)sizeof(content)) return false;
    used += n;

    for (size_t i = 0; i < parent_count; i++) {
        if (!parent_shas[i] || parent_shas[i][0] == '\0') continue;
        n = snprintf(content + used, sizeof(content) - used, "parent %s\n", parent_shas[i]);
        if (n < 0 || used + n >= (int)sizeof(content)) return false;
        used += n;
    }

    n = snprintf(content + used, sizeof(content) - used,
                 "author Test <test@test.com> %lld +0000\n"
                 "committer Test <test@test.com> %lld +0000\n"
                 "\n%s\n",
                 (long long)committer_time, (long long)committer_time, message);
    if (n < 0 || used + n >= (int)sizeof(content)) return false;
    used += n;

    return git_write_object(repo, GitObjectType::Commit, content, (size_t)used, out_sha);
}

static bool set_contains(const MergeBaseSet* set, const char* sha) {
    if (!set || !sha) return false;
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->shas[i], sha) == 0) return true;
    }
    return false;
}

// ============================================================================
// git_read_commit / walk_info parent parsing
// ============================================================================

TEST(walk_info_octopus_parents_and_timestamp) {
    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));
    TEST_ASSERT_TRUE(head.tree_sha[0] != '\0');

    // Build 10 distinct root-ish parents by chaining from HEAD with unique messages
    // so SHAs differ; then one octopus with all 10 as parents.
    char parent_shas[10][41] = {};
    const char* parent_ptrs[10] = {};
    for (int i = 0; i < 10; i++) {
        char msg[64];
        snprintf(msg, sizeof(msg), "octopus-leaf-%d", i);
        // Independent root commits (unique messages) as octopus parents
        TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha,
            nullptr, 0, 1000 + i, msg, parent_shas[i]));
        parent_ptrs[i] = parent_shas[i];
    }

    char octopus[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha,
        parent_ptrs, 10, 5000, "octopus merge", octopus));

    // git_read_commit must still parse author/committer after 10 parents
    GitCommit oc = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, octopus, &oc));
    TEST_ASSERT_STREQ(oc.parent_sha, parent_shas[0]);
    TEST_ASSERT_STREQ(oc.parent2_sha, parent_shas[1]);
    TEST_ASSERT_EQ(oc.committer_time, 5000);
    TEST_ASSERT_TRUE(strstr(oc.message, "octopus") != nullptr);

    // walk_info must return all 10 parents
    GitCommitWalkInfo info = {};
    TEST_ASSERT_TRUE(git_commit_walk_info(&repo, octopus, &info));
    TEST_ASSERT_EQ(info.parent_count, 10u);
    TEST_ASSERT_EQ(info.committer_time, 5000);
    for (int i = 0; i < 10; i++) {
        TEST_ASSERT_STREQ(info.parents[i], parent_shas[i]);
    }
    git_commit_walk_info_free(&info);

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

// ============================================================================
// Merge-base: linear / diamond / criss-cross / unrelated / FF
// ============================================================================

TEST(merge_base_same_commit) {
    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    MergeBaseSet set = {};
    TEST_ASSERT_TRUE(git_merge_bases(&repo, repo.head_sha, repo.head_sha, &set));
    TEST_ASSERT_EQ(set.count, 1u);
    TEST_ASSERT_STREQ(set.shas[0], repo.head_sha);
    git_merge_base_set_free(&set);

    char single[41] = {};
    TEST_ASSERT_TRUE(git_merge_base_single(&repo, repo.head_sha, repo.head_sha, single, sizeof(single)));
    TEST_ASSERT_STREQ(single, repo.head_sha);

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

TEST(merge_base_linear_ancestor) {
    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));
    if (head.parent_sha[0] == '\0') {
        git_repo_close(&repo);
        cleanup_mb_test_repo();
        TEST_SKIP("Need parent commit");
    }

    // base(HEAD, parent) == parent
    char base[41] = {};
    TEST_ASSERT_TRUE(git_merge_base_single(&repo, repo.head_sha, head.parent_sha, base, sizeof(base)));
    TEST_ASSERT_STREQ(base, head.parent_sha);

    // Symmetric
    char base2[41] = {};
    TEST_ASSERT_TRUE(git_merge_base_single(&repo, head.parent_sha, repo.head_sha, base2, sizeof(base2)));
    TEST_ASSERT_STREQ(base2, head.parent_sha);

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

TEST(merge_base_diamond) {
    //     base
    //    /    \
    //   A      B
    //    \    /
    //     merge (we only need A vs B → base)
    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    char base_sha[41] = {};
    strcpy_s(base_sha, repo.head_sha);

    const char* p_base[1] = { base_sha };
    char a_sha[41] = {}, b_sha[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_base, 1, 2000, "side-A", a_sha));
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_base, 1, 2001, "side-B", b_sha));

    char base[41] = {};
    TEST_ASSERT_TRUE(git_merge_base_single(&repo, a_sha, b_sha, base, sizeof(base)));
    TEST_ASSERT_STREQ(base, base_sha);

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

TEST(merge_base_criss_cross_multiple) {
    // Classic criss-cross with two best bases X and Y:
    //
    //        root
    //       /    \
    //      X      Y
    //      |\    /|
    //      | \  / |
    //      |  \/  |
    //      |  /\  |
    //      | /  \ |
    //      A'    B'
    //
    // A' parents = X, Y
    // B' parents = Y, X  (same two parents, different commit → still bases {X,Y})
    // Actually for two distinct best bases that are not ancestors of each other:
    // A' = merge(X, Y), B' = merge(X, Y) with different messages — merge-base is {X,Y}.
    //
    // Better classic:
    //   root
    //   /  \
    //  X    Y
    //  |    |
    //  A    B
    // then A2 = parents(A, Y), B2 = parents(B, X)
    // merge-base(A2, B2) = {X, Y}

    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    char root[41];
    strcpy_s(root, repo.head_sha);
    const char* p_root[1] = { root };

    char x[41] = {}, y[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_root, 1, 1000, "X", x));
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_root, 1, 1001, "Y", y));

    const char* p_x[1] = { x };
    const char* p_y[1] = { y };
    char a[41] = {}, b[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_x, 1, 2000, "A", a));
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_y, 1, 2001, "B", b));

    // A2 parents = A, Y ; B2 parents = B, X
    const char* p_a2[2] = { a, y };
    const char* p_b2[2] = { b, x };
    char a2[41] = {}, b2[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_a2, 2, 3000, "A2", a2));
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_b2, 2, 3001, "B2", b2));

    MergeBaseSet set = {};
    TEST_ASSERT_TRUE(git_merge_bases(&repo, a2, b2, &set));
    TEST_ASSERT_EQ(set.count, 2u);
    TEST_ASSERT_TRUE(set_contains(&set, x));
    TEST_ASSERT_TRUE(set_contains(&set, y));
    git_merge_base_set_free(&set);

    // Single convenience must refuse multi-base
    char single[41] = {};
    TEST_ASSERT_FALSE(git_merge_base_single(&repo, a2, b2, single, sizeof(single)));

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

TEST(merge_base_unrelated_empty) {
    // Two independent root commits → no common ancestor
    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    char r1[41] = {}, r2[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, nullptr, 0, 10, "root-1", r1));
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, nullptr, 0, 11, "root-2", r2));

    MergeBaseSet set = {};
    TEST_ASSERT_TRUE(git_merge_bases(&repo, r1, r2, &set));
    TEST_ASSERT_EQ(set.count, 0u);
    git_merge_base_set_free(&set);

    char single[41] = {};
    TEST_ASSERT_FALSE(git_merge_base_single(&repo, r1, r2, single, sizeof(single)));

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

TEST(merge_base_through_octopus_history) {
    // Ensure the walker follows parent[2+] (not just parent/parent2).
    // Graph: roots P0..P9 → octopus O → child C
    // merge-base(C, P5) should be P5.
    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }

    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    GitCommit head = {};
    TEST_ASSERT_TRUE(git_read_commit(&repo, repo.head_sha, &head));

    char parents[10][41] = {};
    const char* parent_ptrs[10] = {};
    for (int i = 0; i < 10; i++) {
        char msg[32];
        snprintf(msg, sizeof(msg), "leaf-%d", i);
        TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, nullptr, 0,
            100 + i, msg, parents[i]));
        parent_ptrs[i] = parents[i];
    }

    char octopus[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, parent_ptrs, 10,
        500, "octopus", octopus));

    const char* p_o[1] = { octopus };
    char child[41] = {};
    TEST_ASSERT_TRUE(write_commit_with_parents(&repo, head.tree_sha, p_o, 1,
        600, "child-of-octopus", child));

    char base[41] = {};
    TEST_ASSERT_TRUE(git_merge_base_single(&repo, child, parents[5], base, sizeof(base)));
    TEST_ASSERT_STREQ(base, parents[5]);

    // Also: merge-base of child and parents[9] via 10th parent edge
    TEST_ASSERT_TRUE(git_merge_base_single(&repo, child, parents[9], base, sizeof(base)));
    TEST_ASSERT_STREQ(base, parents[9]);

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}

TEST(merge_base_null_inputs) {
    MergeBaseSet set = {};
    TEST_ASSERT_FALSE(git_merge_bases(nullptr, "a", "b", &set));

    if (!create_mb_test_repo()) {
        TEST_SKIP("Could not create temp test repo");
    }
    GitRepository repo = {};
    if (!git_repo_open(&repo, g_mb_test_repo)) {
        cleanup_mb_test_repo();
        TEST_SKIP("Could not open temp repo");
    }

    TEST_ASSERT_FALSE(git_merge_bases(&repo, nullptr, repo.head_sha, &set));
    TEST_ASSERT_FALSE(git_merge_bases(&repo, repo.head_sha, nullptr, &set));
    TEST_ASSERT_FALSE(git_merge_bases(&repo, repo.head_sha, repo.head_sha, nullptr));
    TEST_ASSERT_FALSE(git_merge_bases(&repo, "", repo.head_sha, &set));

    char out[41];
    TEST_ASSERT_FALSE(git_merge_base_single(&repo, repo.head_sha, repo.head_sha, out, 10));

    git_repo_close(&repo);
    cleanup_mb_test_repo();
}
