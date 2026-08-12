// git_merge_ops.cpp - Three-way merge apply, continue, abort, state
// Included after git_merge.cpp in the unity build.

#include "app.h"

// Forward decls used across git modules (static in their TUs; available via unity include order)
// delete_workfile / git_make_worktree_path / git_ensure_worktree_parent_dirs live in git layer

// Test-only fault injection: 0=off (see app.h for boundary IDs)
static int g_merge_test_crash_point = 0;

void git_merge_test_set_crash_point(int point) {
    g_merge_test_crash_point = point;
}

int git_merge_test_get_crash_point() {
    return g_merge_test_crash_point;
}

// Returns true if this boundary should simulate a crash (leaves state as-is).
static bool merge_test_crash_here(int point, MergeResult* result, const char* label) {
    if (g_merge_test_crash_point != point) return false;
    if (result) {
        result->outcome = MergeOutcome::Failed;
        snprintf(result->error_message, sizeof(result->error_message),
                 "Test fault injection at %s", label ? label : "boundary");
    }
    return true;
}

// ============================================================================
// State paths
// ============================================================================

static bool merge_git_path(GitRepository* repo, const wchar_t* leaf, wchar_t* out, size_t out_count) {
    if (!repo || !leaf || !out) return false;
    wchar_t git_dir[Git::MAX_PATH_LEN];
    utf8_to_wide_n(repo->git_dir, git_dir, Git::MAX_PATH_LEN);
    swprintf_s(out, out_count, L"%s\\%s", git_dir, leaf);
    return true;
}

static bool merge_file_exists(const wchar_t* path) {
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool merge_write_text(const wchar_t* path, const char* text) {
    return write_file_atomic_durable(path, text, strlen(text));
}

static bool merge_read_text(const wchar_t* path, char* out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = ReadFile(f, out, (DWORD)(out_size - 1), &n, nullptr);
    CloseHandle(f);
    if (!ok) return false;
    out[n] = '\0';
    // Trim trailing whitespace/newlines
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return true;
}

static bool merge_delete_file(const wchar_t* path) {
    if (!merge_file_exists(path)) return true;
    return DeleteFileW(path) != 0;
}

bool git_merge_in_progress(GitRepository* repo) {
    if (!repo || !repo->is_valid) return false;
    wchar_t path[Git::MAX_PATH_LEN];
    if (!merge_git_path(repo, L"MERGE_HEAD", path, Git::MAX_PATH_LEN)) return false;
    return merge_file_exists(path);
}

bool git_merge_apply_complete(GitRepository* repo) {
    if (!repo || !repo->is_valid) return false;
    if (!git_merge_in_progress(repo)) return true;
    wchar_t path[Git::MAX_PATH_LEN];
    if (!merge_git_path(repo, L"gitsmarter-merge-apply", path, Git::MAX_PATH_LEN)) return false;
    // Missing marker = complete (or legacy). Marker present with "incomplete" = blocked.
    if (!merge_file_exists(path)) return true;
    char buf[64] = {};
    if (!merge_read_text(path, buf, sizeof(buf))) return false;
    return _stricmp(buf, "complete") == 0;
}

GitRepoState git_repo_state(GitRepository* repo) {
    if (git_merge_in_progress(repo)) return GitRepoState::Merging;
    return GitRepoState::Normal;
}

size_t git_merge_conflict_count(GitRepository* repo) {
    if (!repo || !repo->is_valid) return 0;
    GitIndexFull index = {};
    if (!git_index_open_full(repo, &index)) return 0;
    size_t count = 0;
    const char* last = nullptr;
    for (size_t i = 0; i < index.entry_count; i++) {
        if (index.entries[i].stage == 0) continue;
        if (!last || strcmp(last, index.entries[i].path) != 0) {
            count++;
            last = index.entries[i].path;
        }
    }
    git_index_close_full(&index);
    return count;
}

bool git_merge_read_msg(GitRepository* repo, char* out_msg, size_t out_size) {
    if (!out_msg || out_size == 0) return false;
    out_msg[0] = '\0';
    wchar_t path[Git::MAX_PATH_LEN];
    if (!merge_git_path(repo, L"MERGE_MSG", path, Git::MAX_PATH_LEN)) return false;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = ReadFile(f, out_msg, (DWORD)(out_size - 1), &n, nullptr);
    CloseHandle(f);
    if (!ok) { out_msg[0] = '\0'; return false; }
    out_msg[n] = '\0';
    return true;
}

static void merge_clear_state_files(GitRepository* repo) {
    wchar_t path[Git::MAX_PATH_LEN];
    if (merge_git_path(repo, L"MERGE_HEAD", path, Git::MAX_PATH_LEN)) merge_delete_file(path);
    if (merge_git_path(repo, L"MERGE_MSG", path, Git::MAX_PATH_LEN)) merge_delete_file(path);
    if (merge_git_path(repo, L"MERGE_MODE", path, Git::MAX_PATH_LEN)) merge_delete_file(path);
    if (merge_git_path(repo, L"ORIG_HEAD", path, Git::MAX_PATH_LEN)) merge_delete_file(path);
    if (merge_git_path(repo, L"gitsmarter-merge-apply", path, Git::MAX_PATH_LEN)) merge_delete_file(path);
    if (merge_git_path(repo, L"gitsmarter-merge-paths", path, Git::MAX_PATH_LEN)) merge_delete_file(path);
}

// ============================================================================
// Content three-way merge
// ============================================================================

static bool merge_is_binary(const char* data, size_t size) {
    size_t n = size < 8192 ? size : 8192;
    for (size_t i = 0; i < n; i++) {
        if (data[i] == '\0') return true;
    }
    return false;
}

static char merge_dominant_eol(const char* a, size_t asz, const char* b, size_t bsz, const char* c, size_t csz) {
    // Return '\r' if CRLF dominant, else '\n' only marker style (we emit \n or \r\n)
    size_t crlf = 0, lf = 0;
    auto count = [&](const char* d, size_t s) {
        if (!d) return;
        for (size_t i = 0; i < s; i++) {
            if (d[i] == '\n') {
                if (i > 0 && d[i - 1] == '\r') crlf++;
                else lf++;
            }
        }
    };
    count(a, asz); count(b, bsz); count(c, csz);
    return (crlf > lf) ? '\r' : '\n';  // '\r' means use CRLF
}

struct MergeLines {
    char** lines = nullptr;
    size_t count = 0;
};

static void merge_free_lines(MergeLines* ml) {
    if (!ml || !ml->lines) return;
    for (size_t i = 0; i < ml->count; i++) delete[] ml->lines[i];
    delete[] ml->lines;
    ml->lines = nullptr;
    ml->count = 0;
}

static bool merge_split_lines(const char* text, size_t text_len, MergeLines* out) {
    out->lines = nullptr;
    out->count = 0;
    if (!text || text_len == 0) return true;

    size_t line_count = 1;
    for (size_t i = 0; i < text_len; i++) {
        if (text[i] == '\n') line_count++;
    }
    out->lines = new (std::nothrow) char*[line_count];
    if (!out->lines) return false;

    const char* start = text;
    for (size_t i = 0; i <= text_len; i++) {
        if (i == text_len || text[i] == '\n') {
            size_t len = (text + i) - start;
            if (len > 0 && start[len - 1] == '\r') len--;
            char* line = new (std::nothrow) char[len + 1];
            if (!line) { merge_free_lines(out); return false; }
            memcpy(line, start, len);
            line[len] = '\0';
            out->lines[out->count++] = line;
            start = text + i + 1;
        }
    }
    return true;
}

// Region over base: either unchanged take, or change from base->side
struct DiffRegion {
    size_t base_begin, base_end;  // half-open on base lines
    size_t side_begin, side_end;  // half-open on side lines
};

// Greedy alignment: produce change regions of side vs base (similar to diff_lcs_simple spirit)
static bool merge_diff_regions(char** base, size_t bc, char** side, size_t sc,
                               DiffRegion** out_regs, size_t* out_count) {
    *out_regs = nullptr;
    *out_count = 0;
    DiffRegion* regs = new (std::nothrow) DiffRegion[bc + sc + 1];
    if (!regs) return false;
    size_t rc = 0;
    size_t bi = 0, si = 0;
    const size_t LOOKAHEAD = 100;

    while (bi < bc || si < sc) {
        if (bi < bc && si < sc && strcmp(base[bi], side[si]) == 0) {
            bi++; si++;
            continue;
        }
        // Start of a change region
        size_t b0 = bi, s0 = si;
        size_t old_match = sc, new_match = bc;
        if (bi < bc) {
            for (size_t k = si; k < sc && k < si + LOOKAHEAD; k++) {
                if (strcmp(base[bi], side[k]) == 0) { old_match = k; break; }
            }
        }
        if (si < sc) {
            for (size_t k = bi; k < bc && k < bi + LOOKAHEAD; k++) {
                if (strcmp(side[si], base[k]) == 0) { new_match = k; break; }
            }
        }
        if (old_match < sc && (new_match >= bc || (old_match - si) <= (new_match - bi))) {
            // Deletions then match: side inserted lines before matching base[bi]
            si = old_match;
        } else if (new_match < bc) {
            bi = new_match;
        } else {
            // No match in lookahead — consume one from each if possible
            if (bi < bc) bi++;
            if (si < sc) si++;
        }
        // Extend until we resync
        while (bi < bc && si < sc && strcmp(base[bi], side[si]) != 0) {
            // Prefer advancing the side that finds a match sooner
            bool found = false;
            for (size_t k = 1; k <= LOOKAHEAD && !found; k++) {
                if (bi + k < bc && si < sc && strcmp(base[bi + k], side[si]) == 0) {
                    bi += k; found = true;
                } else if (si + k < sc && bi < bc && strcmp(base[bi], side[si + k]) == 0) {
                    si += k; found = true;
                }
            }
            if (!found) {
                if (bi < bc) bi++;
                if (si < sc) si++;
            }
        }
        regs[rc++] = { b0, bi, s0, si };
    }

    *out_regs = regs;
    *out_count = rc;
    return true;
}

// Three-way line merge. On clean success fills out_data/out_size (caller delete[]).
// On conflict fills out_data with markers. Sets *had_conflict.
static bool merge_content_three_way(
    const char* base_d, size_t base_sz,
    const char* ours_d, size_t ours_sz,
    const char* theirs_d, size_t theirs_sz,
    const char* theirs_label,
    char** out_data, size_t* out_size, bool* had_conflict) {

    *out_data = nullptr;
    *out_size = 0;
    *had_conflict = false;

    // Trivial SHA-equivalent cases handled by caller; here we still handle content equality
    if (base_sz == ours_sz && base_d && ours_d && memcmp(base_d, ours_d, base_sz) == 0) {
        *out_data = new (std::nothrow) char[theirs_sz ? theirs_sz : 1];
        if (!*out_data) return false;
        if (theirs_sz) memcpy(*out_data, theirs_d, theirs_sz);
        *out_size = theirs_sz;
        return true;
    }
    if (base_sz == theirs_sz && base_d && theirs_d && memcmp(base_d, theirs_d, base_sz) == 0) {
        *out_data = new (std::nothrow) char[ours_sz ? ours_sz : 1];
        if (!*out_data) return false;
        if (ours_sz) memcpy(*out_data, ours_d, ours_sz);
        *out_size = ours_sz;
        return true;
    }
    if (ours_sz == theirs_sz && ours_d && theirs_d && memcmp(ours_d, theirs_d, ours_sz) == 0) {
        *out_data = new (std::nothrow) char[ours_sz ? ours_sz : 1];
        if (!*out_data) return false;
        if (ours_sz) memcpy(*out_data, ours_d, ours_sz);
        *out_size = ours_sz;
        return true;
    }

    if (merge_is_binary(ours_d, ours_sz) || merge_is_binary(theirs_d, theirs_sz) ||
        merge_is_binary(base_d, base_sz)) {
        // Binary conflict: keep ours content for worktree; caller still writes stages
        *had_conflict = true;
        *out_data = new (std::nothrow) char[ours_sz ? ours_sz : 1];
        if (!*out_data) return false;
        if (ours_sz) memcpy(*out_data, ours_d, ours_sz);
        *out_size = ours_sz;
        return true;
    }

    MergeLines base_l = {}, ours_l = {}, theirs_l = {};
    if (!merge_split_lines(base_d, base_sz, &base_l) ||
        !merge_split_lines(ours_d, ours_sz, &ours_l) ||
        !merge_split_lines(theirs_d, theirs_sz, &theirs_l)) {
        merge_free_lines(&base_l); merge_free_lines(&ours_l); merge_free_lines(&theirs_l);
        return false;
    }

    DiffRegion* ours_regs = nullptr; size_t ours_rc = 0;
    DiffRegion* theirs_regs = nullptr; size_t theirs_rc = 0;
    if (!merge_diff_regions(base_l.lines, base_l.count, ours_l.lines, ours_l.count, &ours_regs, &ours_rc) ||
        !merge_diff_regions(base_l.lines, base_l.count, theirs_l.lines, theirs_l.count, &theirs_regs, &theirs_rc)) {
        delete[] ours_regs; delete[] theirs_regs;
        merge_free_lines(&base_l); merge_free_lines(&ours_l); merge_free_lines(&theirs_l);
        return false;
    }

    // Build output using a growable buffer
    size_t cap = base_sz + ours_sz + theirs_sz + 4096;
    char* buf = new (std::nothrow) char[cap];
    if (!buf) {
        delete[] ours_regs; delete[] theirs_regs;
        merge_free_lines(&base_l); merge_free_lines(&ours_l); merge_free_lines(&theirs_l);
        return false;
    }
    size_t len = 0;
    auto ensure = [&](size_t need) -> bool {
        if (len + need <= cap) return true;
        size_t nc = cap * 2;
        while (nc < len + need) nc *= 2;
        char* nbuf = new (std::nothrow) char[nc];
        if (!nbuf) return false;
        memcpy(nbuf, buf, len);
        delete[] buf;
        buf = nbuf;
        cap = nc;
        return true;
    };
    auto append_str = [&](const char* s) -> bool {
        size_t n = strlen(s);
        if (!ensure(n)) return false;
        memcpy(buf + len, s, n);
        len += n;
        return true;
    };
    auto append_line = [&](const char* line, bool crlf) -> bool {
        size_t n = strlen(line);
        if (!ensure(n + 2)) return false;
        memcpy(buf + len, line, n);
        len += n;
        if (crlf) buf[len++] = '\r';
        buf[len++] = '\n';
        return true;
    };

    bool crlf = merge_dominant_eol(base_d, base_sz, ours_d, ours_sz, theirs_d, theirs_sz) == '\r';
    bool conflict = false;
    const char* label = (theirs_label && theirs_label[0]) ? theirs_label : "theirs";

    size_t bi = 0;
    size_t oi = 0, ti = 0;  // region indices

    while (bi < base_l.count || oi < ours_rc || ti < theirs_rc) {
        // Advance region pointers to those covering bi or starting at/after bi
        while (oi < ours_rc && ours_regs[oi].base_end <= bi) oi++;
        while (ti < theirs_rc && theirs_regs[ti].base_end <= bi) ti++;

        bool o_here = (oi < ours_rc && ours_regs[oi].base_begin <= bi && bi < ours_regs[oi].base_end);
        bool t_here = (ti < theirs_rc && theirs_regs[ti].base_begin <= bi && bi < theirs_regs[ti].base_end);

        if (!o_here && !t_here) {
            // Unchanged base line (or past base with only trailing side inserts handled below)
            if (bi < base_l.count) {
                if (!append_line(base_l.lines[bi], crlf)) goto fail;
                bi++;
                continue;
            }
            break;
        }

        // If a region starts after bi, emit base until then
        size_t next_change = base_l.count;
        if (oi < ours_rc && ours_regs[oi].base_begin >= bi && !o_here)
            next_change = ours_regs[oi].base_begin < next_change ? ours_regs[oi].base_begin : next_change;
        if (ti < theirs_rc && theirs_regs[ti].base_begin >= bi && !t_here)
            next_change = theirs_regs[ti].base_begin < next_change ? theirs_regs[ti].base_begin : next_change;

        if (!o_here && !t_here) {
            // handled above
        }

        // Align to next region start if neither covers bi
        if (!o_here && !t_here && bi < next_change) {
            while (bi < next_change && bi < base_l.count) {
                if (!append_line(base_l.lines[bi], crlf)) goto fail;
                bi++;
            }
            continue;
        }

        // Collect overlapping regions
        size_t o_reg = o_here ? oi : SIZE_MAX;
        size_t t_reg = t_here ? ti : SIZE_MAX;

        // Expand to full region spans for overlap
        size_t b_lo = bi, b_hi = bi + 1;
        if (o_reg != SIZE_MAX) {
            b_lo = ours_regs[o_reg].base_begin < b_lo ? ours_regs[o_reg].base_begin : b_lo;
            b_hi = ours_regs[o_reg].base_end > b_hi ? ours_regs[o_reg].base_end : b_hi;
        }
        if (t_reg != SIZE_MAX) {
            b_lo = theirs_regs[t_reg].base_begin < b_lo ? theirs_regs[t_reg].base_begin : b_lo;
            b_hi = theirs_regs[t_reg].base_end > b_hi ? theirs_regs[t_reg].base_end : b_hi;
        }
        // If only one side, may need to include insert-only regions (base_begin==base_end)
        if (o_reg == SIZE_MAX && oi < ours_rc && ours_regs[oi].base_begin == bi &&
            ours_regs[oi].base_begin == ours_regs[oi].base_end) {
            o_reg = oi;
        }
        if (t_reg == SIZE_MAX && ti < theirs_rc && theirs_regs[ti].base_begin == bi &&
            theirs_regs[ti].base_begin == theirs_regs[ti].base_end) {
            t_reg = ti;
        }

        if (o_reg != SIZE_MAX && t_reg == SIZE_MAX) {
            // Only ours changed
            DiffRegion& r = ours_regs[o_reg];
            for (size_t i = r.side_begin; i < r.side_end; i++) {
                if (!append_line(ours_l.lines[i], crlf)) goto fail;
            }
            bi = r.base_end > bi ? r.base_end : bi + 1;
            oi = o_reg + 1;
            continue;
        }
        if (t_reg != SIZE_MAX && o_reg == SIZE_MAX) {
            DiffRegion& r = theirs_regs[t_reg];
            for (size_t i = r.side_begin; i < r.side_end; i++) {
                if (!append_line(theirs_l.lines[i], crlf)) goto fail;
            }
            bi = r.base_end > bi ? r.base_end : bi + 1;
            ti = t_reg + 1;
            continue;
        }

        // Both changed — check identical replacements
        if (o_reg != SIZE_MAX && t_reg != SIZE_MAX) {
            DiffRegion& ro = ours_regs[o_reg];
            DiffRegion& rt = theirs_regs[t_reg];
            bool same = (ro.side_end - ro.side_begin) == (rt.side_end - rt.side_begin);
            if (same) {
                for (size_t i = 0; same && i < (ro.side_end - ro.side_begin); i++) {
                    if (strcmp(ours_l.lines[ro.side_begin + i], theirs_l.lines[rt.side_begin + i]) != 0)
                        same = false;
                }
            }
            if (same) {
                for (size_t i = ro.side_begin; i < ro.side_end; i++) {
                    if (!append_line(ours_l.lines[i], crlf)) goto fail;
                }
                bi = (ro.base_end > rt.base_end ? ro.base_end : rt.base_end);
                if (bi < bi) {} // silence
                oi = o_reg + 1;
                ti = t_reg + 1;
                continue;
            }

            // Conflict region (widen to cover both)
            conflict = true;
            size_t b_end = ro.base_end > rt.base_end ? ro.base_end : rt.base_end;
            if (!append_str("<<<<<<< HEAD\n")) goto fail;
            if (crlf && !ensure(1)) goto fail;
            // rewrite last NL as CRLF if needed — keep simple LF markers then lines
            // Actually use append_line for markers without double nl
            // Fix: markers already include \n in append_str

            for (size_t i = ro.side_begin; i < ro.side_end; i++) {
                if (!append_line(ours_l.lines[i], crlf)) goto fail;
            }
            if (!append_str("=======\n")) goto fail;
            for (size_t i = rt.side_begin; i < rt.side_end; i++) {
                if (!append_line(theirs_l.lines[i], crlf)) goto fail;
            }
            if (!append_str(">>>>>>> ")) goto fail;
            if (!append_str(label)) goto fail;
            if (!append_str("\n")) goto fail;

            bi = b_end;
            oi = o_reg + 1;
            ti = t_reg + 1;
            continue;
        }

        // Fallback advance
        if (bi < base_l.count) {
            if (!append_line(base_l.lines[bi], crlf)) goto fail;
            bi++;
        } else break;
    }

    // Trailing insert-only regions
    while (oi < ours_rc) {
        DiffRegion& r = ours_regs[oi++];
        // check overlap with remaining theirs
        bool overlap = false;
        while (ti < theirs_rc && theirs_regs[ti].base_begin < r.base_end) {
            // treat as conflict if both have trailing inserts at same base point
            DiffRegion& rt = theirs_regs[ti];
            if (rt.base_begin == r.base_begin && rt.base_end == r.base_end) {
                conflict = true;
                if (!append_str("<<<<<<< HEAD\n")) goto fail;
                for (size_t i = r.side_begin; i < r.side_end; i++)
                    if (!append_line(ours_l.lines[i], crlf)) goto fail;
                if (!append_str("=======\n")) goto fail;
                for (size_t i = rt.side_begin; i < rt.side_end; i++)
                    if (!append_line(theirs_l.lines[i], crlf)) goto fail;
                if (!append_str(">>>>>>> ")) goto fail;
                if (!append_str(label)) goto fail;
                if (!append_str("\n")) goto fail;
                ti++;
                overlap = true;
                break;
            }
            break;
        }
        if (!overlap) {
            for (size_t i = r.side_begin; i < r.side_end; i++)
                if (!append_line(ours_l.lines[i], crlf)) goto fail;
        }
    }
    while (ti < theirs_rc) {
        DiffRegion& r = theirs_regs[ti++];
        for (size_t i = r.side_begin; i < r.side_end; i++)
            if (!append_line(theirs_l.lines[i], crlf)) goto fail;
    }

    delete[] ours_regs;
    delete[] theirs_regs;
    merge_free_lines(&base_l);
    merge_free_lines(&ours_l);
    merge_free_lines(&theirs_l);

    *out_data = buf;
    *out_size = len;
    *had_conflict = conflict;
    return true;

fail:
    delete[] buf;
    delete[] ours_regs;
    delete[] theirs_regs;
    merge_free_lines(&base_l);
    merge_free_lines(&ours_l);
    merge_free_lines(&theirs_l);
    return false;
}

// ============================================================================
// Compact plan entry
// ============================================================================

enum class MergePlanKind : uint8_t { Clean, Conflict, Delete };
enum class MergeConflictKind : uint8_t {
    None = 0, Content, ModifyDelete, AddAdd, DirectoryFile,
    Binary, Gitlink, CaseClash,
    RenameModify, RenameDelete, RenameRename, RenameAdd
};

struct MergePlanEntry {
    char path[Git::MAX_PATH_LEN];
    uint32_t mode_base = 0, mode_ours = 0, mode_theirs = 0, mode_result = 0;
    char sha_base[41] = {}, sha_ours[41] = {}, sha_theirs[41] = {}, sha_result[41] = {};
    MergePlanKind kind = MergePlanKind::Clean;
    MergeConflictKind conflict_kind = MergeConflictKind::None;
    // For conflicted text, worktree content may be pre-materialized blob sha_result
    // or markers written at apply time from stages
    bool worktree_is_markers = false;
    bool worktree_delete = false;
    bool worktree_use_ours = false;  // binary conflict
    bool worktree_use_theirs = false; // modify/delete where theirs modified
    // D/F: write blob to alternate path (path~label) instead of clobbering a directory
    char worktree_alt_path[Git::MAX_PATH_LEN] = {};
};

struct MergePlan {
    MergePlanEntry* entries = nullptr;
    size_t count = 0;
    size_t capacity = 0;
    size_t conflict_count = 0;

    bool push(const MergePlanEntry& e) {
        if (count >= capacity) {
            size_t nc = capacity == 0 ? 64 : capacity * 2;
            MergePlanEntry* n = new (std::nothrow) MergePlanEntry[nc];
            if (!n) return false;
            if (entries) {
                for (size_t i = 0; i < count; i++) n[i] = entries[i];
                delete[] entries;
            }
            entries = n;
            capacity = nc;
        }
        entries[count++] = e;
        if (e.kind == MergePlanKind::Conflict) conflict_count++;
        return true;
    }
    void free_plan() {
        delete[] entries;
        entries = nullptr;
        count = capacity = conflict_count = 0;
    }
};

static int merge_path_cmp(const void* a, const void* b) {
    return strcmp(static_cast<const GitIndexEntry*>(a)->path,
                  static_cast<const GitIndexEntry*>(b)->path);
}

static int merge_index_path_stage_cmp(const void* a, const void* b) {
    const auto* ea = static_cast<const GitIndexEntryFull*>(a);
    const auto* eb = static_cast<const GitIndexEntryFull*>(b);
    int c = strcmp(ea->path, eb->path);
    if (c != 0) return c;
    return static_cast<int>(ea->stage) - static_cast<int>(eb->stage);
}

static const GitIndexEntry* merge_find_path(const GitIndexEntry* arr, size_t n, const char* path) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(path, arr[mid].path);
        if (c == 0) return &arr[mid];
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return nullptr;
}

// True if any sorted flat-tree path is under dir/ (directory side of a D/F clash).
static bool merge_tree_has_child_under(const GitIndexEntry* arr, size_t n, const char* dir) {
    if (!arr || !dir || !dir[0] || n == 0) return false;
    char prefix[Git::MAX_PATH_LEN];
    int plen = snprintf(prefix, sizeof(prefix), "%s/", dir);
    if (plen <= 0 || (size_t)plen >= sizeof(prefix)) return false;

    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(arr[mid].path, prefix);
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo < n && strncmp(arr[lo].path, prefix, (size_t)plen) == 0) return true;
    return false;
}

// Case-insensitive path equality for NTFS clash detection
static bool merge_path_iequal(const char* a, const char* b) {
    return _stricmp(a, b) == 0;
}

// ---------------------------------------------------------------------------
// Exact-SHA rename detection (v1 — no similarity)
// ---------------------------------------------------------------------------

struct MergeRename {
    char src[Git::MAX_PATH_LEN];
    char dst[Git::MAX_PATH_LEN];
    char sha[41];
    uint32_t mode = 0;
};

static size_t merge_collect_exact_renames(const GitIndexEntry* base, size_t bc,
                                         const GitIndexEntry* side, size_t sc,
                                         MergeRename* out, size_t cap) {
    // deleted[i] = in base, not in side; added[j] = in side, not in base
    // Match by identical sha+mode (exact rename).
    if (!base || !side || !out || cap == 0) return 0;

    size_t del_n = 0, add_n = 0;
    // Upper bound: bc deletes, sc adds
    const GitIndexEntry** dels = new (std::nothrow) const GitIndexEntry*[bc > 0 ? bc : 1];
    const GitIndexEntry** adds = new (std::nothrow) const GitIndexEntry*[sc > 0 ? sc : 1];
    if (!dels || !adds) {
        delete[] dels; delete[] adds;
        return 0;
    }

    size_t bi = 0, si = 0;
    while (bi < bc || si < sc) {
        int cmp = 0;
        if (bi >= bc) cmp = 1;
        else if (si >= sc) cmp = -1;
        else cmp = strcmp(base[bi].path, side[si].path);

        if (cmp == 0) {
            bi++; si++;
        } else if (cmp < 0) {
            dels[del_n++] = &base[bi++];
        } else {
            adds[add_n++] = &side[si++];
        }
    }

    bool* add_used = new (std::nothrow) bool[add_n > 0 ? add_n : 1];
    if (!add_used) {
        delete[] dels; delete[] adds;
        return 0;
    }
    memset(add_used, 0, add_n * sizeof(bool));

    size_t count = 0;
    for (size_t d = 0; d < del_n && count < cap; d++) {
        for (size_t a = 0; a < add_n; a++) {
            if (add_used[a]) continue;
            if (dels[d]->mode != adds[a]->mode) continue;
            if (strcmp(dels[d]->sha, adds[a]->sha) != 0) continue;
            strcpy_s(out[count].src, dels[d]->path);
            strcpy_s(out[count].dst, adds[a]->path);
            strcpy_s(out[count].sha, dels[d]->sha);
            out[count].mode = dels[d]->mode;
            add_used[a] = true;
            count++;
            break;
        }
    }

    delete[] add_used;
    delete[] dels;
    delete[] adds;
    return count;
}

static MergePlanEntry* merge_plan_find(MergePlan* plan, const char* path) {
    if (!plan || !path) return nullptr;
    for (size_t i = 0; i < plan->count; i++) {
        if (strcmp(plan->entries[i].path, path) == 0) return &plan->entries[i];
    }
    return nullptr;
}

static void merge_plan_remove_path(MergePlan* plan, const char* path) {
    if (!plan || !path) return;
    size_t w = 0;
    for (size_t i = 0; i < plan->count; i++) {
        if (strcmp(plan->entries[i].path, path) == 0) {
            if (plan->entries[i].kind == MergePlanKind::Conflict && plan->conflict_count > 0) {
                plan->conflict_count--;
            }
            continue;
        }
        if (w != i) plan->entries[w] = plan->entries[i];
        w++;
    }
    plan->count = w;
}

// Reclassify plan entries using exact-SHA rename pairs on each side.
static bool merge_apply_exact_sha_renames(GitRepository* repo,
                                          const GitIndexEntry* base, size_t bc,
                                          const GitIndexEntry* ours, size_t oc,
                                          const GitIndexEntry* theirs, size_t tc,
                                          const char* theirs_label,
                                          MergePlan* plan) {
    (void)repo;
    (void)theirs_label;
    constexpr size_t kMaxRenames = 4096;
    MergeRename* ours_r = new (std::nothrow) MergeRename[kMaxRenames];
    MergeRename* theirs_r = new (std::nothrow) MergeRename[kMaxRenames];
    if (!ours_r || !theirs_r) {
        delete[] ours_r; delete[] theirs_r;
        return false;
    }
    size_t ours_rn = merge_collect_exact_renames(base, bc, ours, oc, ours_r, kMaxRenames);
    size_t theirs_rn = merge_collect_exact_renames(base, bc, theirs, tc, theirs_r, kMaxRenames);

    auto find_theirs_rename_src = [&](const char* src) -> MergeRename* {
        for (size_t i = 0; i < theirs_rn; i++) {
            if (strcmp(theirs_r[i].src, src) == 0) return &theirs_r[i];
        }
        return nullptr;
    };
    auto find_ours_rename_dst = [&](const char* dst) -> MergeRename* {
        for (size_t i = 0; i < ours_rn; i++) {
            if (strcmp(ours_r[i].dst, dst) == 0) return &ours_r[i];
        }
        return nullptr;
    };
    auto find_theirs_rename_dst = [&](const char* dst) -> MergeRename* {
        for (size_t i = 0; i < theirs_rn; i++) {
            if (strcmp(theirs_r[i].dst, dst) == 0) return &theirs_r[i];
        }
        return nullptr;
    };

    // Process ours renames
    for (size_t i = 0; i < ours_rn; i++) {
        const MergeRename& oren = ours_r[i];
        const GitIndexEntry* te_src = merge_find_path(theirs, tc, oren.src);
        const GitIndexEntry* te_dst = merge_find_path(theirs, tc, oren.dst);
        const GitIndexEntry* be_src = merge_find_path(base, bc, oren.src);
        MergeRename* tren = find_theirs_rename_src(oren.src);

        if (tren) {
            // Both renamed away from src
            if (strcmp(oren.dst, tren->dst) == 0) {
                // Same target — clean rename (already have clean at dst typically)
                merge_plan_remove_path(plan, oren.src);
                MergePlanEntry* dst = merge_plan_find(plan, oren.dst);
                if (dst) {
                    dst->kind = MergePlanKind::Clean;
                    dst->conflict_kind = MergeConflictKind::None;
                    dst->mode_result = oren.mode;
                    strcpy_s(dst->sha_result, oren.sha);
                    dst->worktree_delete = false;
                }
            } else {
                // Rename/rename different targets
                merge_plan_remove_path(plan, oren.src);
                MergePlanEntry e = {};
                strcpy_s(e.path, oren.dst);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::RenameRename;
                if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
                e.mode_ours = oren.mode; strcpy_s(e.sha_ours, oren.sha);
                e.mode_theirs = tren->mode; strcpy_s(e.sha_theirs, tren->sha);
                e.worktree_use_ours = true;
                e.mode_result = oren.mode; strcpy_s(e.sha_result, oren.sha);
                merge_plan_remove_path(plan, oren.dst);
                merge_plan_remove_path(plan, tren->dst);
                // Keep theirs target as separate conflict note via second entry
                MergePlanEntry e2 = {};
                strcpy_s(e2.path, tren->dst);
                e2.kind = MergePlanKind::Conflict;
                e2.conflict_kind = MergeConflictKind::RenameRename;
                if (be_src) { e2.mode_base = be_src->mode; strcpy_s(e2.sha_base, be_src->sha); }
                e2.mode_ours = oren.mode; strcpy_s(e2.sha_ours, oren.sha);
                e2.mode_theirs = tren->mode; strcpy_s(e2.sha_theirs, tren->sha);
                e2.worktree_use_theirs = true;
                e2.mode_result = tren->mode; strcpy_s(e2.sha_result, tren->sha);
                plan->push(e);
                plan->push(e2);
            }
            continue;
        }

        if (!te_src && !te_dst) {
            // Theirs deleted src and did not add dst → rename/delete
            merge_plan_remove_path(plan, oren.src);
            MergePlanEntry e = {};
            strcpy_s(e.path, oren.dst);
            e.kind = MergePlanKind::Conflict;
            e.conflict_kind = MergeConflictKind::RenameDelete;
            if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
            e.mode_ours = oren.mode; strcpy_s(e.sha_ours, oren.sha);
            e.worktree_use_ours = true;
            e.mode_result = oren.mode; strcpy_s(e.sha_result, oren.sha);
            merge_plan_remove_path(plan, oren.dst);
            plan->push(e);
            continue;
        }

        if (!te_src && te_dst) {
            // Theirs added (or kept) dst independently while ours renamed onto it → rename/add
            // If theirs dst is a rename target from elsewhere, still rename/add on collision
            merge_plan_remove_path(plan, oren.src);
            MergePlanEntry e = {};
            strcpy_s(e.path, oren.dst);
            e.kind = MergePlanKind::Conflict;
            e.conflict_kind = MergeConflictKind::RenameAdd;
            if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
            e.mode_ours = oren.mode; strcpy_s(e.sha_ours, oren.sha);
            e.mode_theirs = te_dst->mode; strcpy_s(e.sha_theirs, te_dst->sha);
            e.worktree_use_ours = true;
            e.mode_result = oren.mode; strcpy_s(e.sha_result, oren.sha);
            merge_plan_remove_path(plan, oren.dst);
            plan->push(e);
            continue;
        }

        if (te_src && !te_dst) {
            // Theirs modified (or kept) src, ours renamed away → rename/modify at dst
            bool theirs_changed = be_src && (strcmp(te_src->sha, be_src->sha) != 0 ||
                                             te_src->mode != be_src->mode);
            merge_plan_remove_path(plan, oren.src);
            merge_plan_remove_path(plan, oren.dst);
            if (theirs_changed) {
                MergePlanEntry e = {};
                strcpy_s(e.path, oren.dst);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::RenameModify;
                if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
                e.mode_ours = oren.mode; strcpy_s(e.sha_ours, oren.sha);
                e.mode_theirs = te_src->mode; strcpy_s(e.sha_theirs, te_src->sha);
                // Content may match if only mode changed; still surface as rename/modify
                e.worktree_use_ours = true;
                e.mode_result = oren.mode; strcpy_s(e.sha_result, oren.sha);
                plan->push(e);
            } else {
                // Theirs unchanged at src — clean rename
                MergePlanEntry e = {};
                strcpy_s(e.path, oren.dst);
                e.kind = MergePlanKind::Clean;
                e.mode_result = oren.mode;
                strcpy_s(e.sha_result, oren.sha);
                plan->push(e);
            }
            continue;
        }

        // te_src && te_dst — unusual; leave plan as-is
        (void)find_ours_rename_dst;
        (void)find_theirs_rename_dst;
    }

    // Theirs-only renames (ours did not rename that src)
    for (size_t i = 0; i < theirs_rn; i++) {
        const MergeRename& tren = theirs_r[i];
        bool ours_also = false;
        for (size_t j = 0; j < ours_rn; j++) {
            if (strcmp(ours_r[j].src, tren.src) == 0) { ours_also = true; break; }
        }
        if (ours_also) continue;

        const GitIndexEntry* oe_src = merge_find_path(ours, oc, tren.src);
        const GitIndexEntry* oe_dst = merge_find_path(ours, oc, tren.dst);
        const GitIndexEntry* be_src = merge_find_path(base, bc, tren.src);

        if (!oe_src && !oe_dst) {
            merge_plan_remove_path(plan, tren.src);
            MergePlanEntry e = {};
            strcpy_s(e.path, tren.dst);
            e.kind = MergePlanKind::Conflict;
            e.conflict_kind = MergeConflictKind::RenameDelete;
            if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
            e.mode_theirs = tren.mode; strcpy_s(e.sha_theirs, tren.sha);
            e.worktree_use_theirs = true;
            e.mode_result = tren.mode; strcpy_s(e.sha_result, tren.sha);
            merge_plan_remove_path(plan, tren.dst);
            plan->push(e);
            continue;
        }
        if (!oe_src && oe_dst) {
            merge_plan_remove_path(plan, tren.src);
            MergePlanEntry e = {};
            strcpy_s(e.path, tren.dst);
            e.kind = MergePlanKind::Conflict;
            e.conflict_kind = MergeConflictKind::RenameAdd;
            if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
            e.mode_ours = oe_dst->mode; strcpy_s(e.sha_ours, oe_dst->sha);
            e.mode_theirs = tren.mode; strcpy_s(e.sha_theirs, tren.sha);
            e.worktree_use_theirs = true;
            e.mode_result = tren.mode; strcpy_s(e.sha_result, tren.sha);
            merge_plan_remove_path(plan, tren.dst);
            plan->push(e);
            continue;
        }
        if (oe_src && !oe_dst) {
            bool ours_changed = be_src && (strcmp(oe_src->sha, be_src->sha) != 0 ||
                                           oe_src->mode != be_src->mode);
            merge_plan_remove_path(plan, tren.src);
            merge_plan_remove_path(plan, tren.dst);
            if (ours_changed) {
                MergePlanEntry e = {};
                strcpy_s(e.path, tren.dst);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::RenameModify;
                if (be_src) { e.mode_base = be_src->mode; strcpy_s(e.sha_base, be_src->sha); }
                e.mode_ours = oe_src->mode; strcpy_s(e.sha_ours, oe_src->sha);
                e.mode_theirs = tren.mode; strcpy_s(e.sha_theirs, tren.sha);
                e.worktree_use_theirs = true;
                e.mode_result = tren.mode; strcpy_s(e.sha_result, tren.sha);
                plan->push(e);
            } else {
                MergePlanEntry e = {};
                strcpy_s(e.path, tren.dst);
                e.kind = MergePlanKind::Clean;
                e.mode_result = tren.mode;
                strcpy_s(e.sha_result, tren.sha);
                plan->push(e);
            }
        }
    }

    delete[] ours_r;
    delete[] theirs_r;
    return true;
}

// Build unique worktree name path~label (git-style D/F unique names).
static void merge_make_unique_path(const char* path, const char* label,
                                   char* out, size_t out_size) {
    const char* lab = (label && label[0]) ? label : "theirs";
    char safe[128];
    size_t i = 0;
    for (; lab[i] && i + 1 < sizeof(safe); i++) {
        char c = lab[i];
        safe[i] = (c == '/' || c == '\\') ? '-' : c;
    }
    safe[i] = '\0';
    snprintf(out, out_size, "%s~%s", path, safe);
}

static bool merge_build_plan(GitRepository* repo,
                             const char* base_tree, const char* ours_tree, const char* theirs_tree,
                             const char* theirs_label,
                             MergePlan* plan) {
    size_t bc = 0, oc = 0, tc = 0;
    GitIndexEntry* base = git_read_tree_flat_alloc(repo, base_tree, &bc);
    GitIndexEntry* ours = git_read_tree_flat_alloc(repo, ours_tree, &oc);
    GitIndexEntry* theirs = git_read_tree_flat_alloc(repo, theirs_tree, &tc);
    if (!base || !ours || !theirs) {
        delete[] base; delete[] ours; delete[] theirs;
        return false;
    }
    if (bc > 1) qsort(base, bc, sizeof(GitIndexEntry), merge_path_cmp);
    if (oc > 1) qsort(ours, oc, sizeof(GitIndexEntry), merge_path_cmp);
    if (tc > 1) qsort(theirs, tc, sizeof(GitIndexEntry), merge_path_cmp);

    // Three-pointer unique paths
    size_t bi = 0, oi = 0, ti = 0;
    while (bi < bc || oi < oc || ti < tc) {
        const char* path = nullptr;
        if (bi < bc) path = base[bi].path;
        if (oi < oc && (!path || strcmp(ours[oi].path, path) < 0)) path = ours[oi].path;
        if (ti < tc && (!path || strcmp(theirs[ti].path, path) < 0)) path = theirs[ti].path;
        if (!path) break;

        const GitIndexEntry* be = (bi < bc && strcmp(base[bi].path, path) == 0) ? &base[bi++] : nullptr;
        const GitIndexEntry* oe = (oi < oc && strcmp(ours[oi].path, path) == 0) ? &ours[oi++] : nullptr;
        const GitIndexEntry* te = (ti < tc && strcmp(theirs[ti].path, path) == 0) ? &theirs[ti++] : nullptr;

        // D/F helpers: file at path vs directory children under path/
        auto tree_has_file_prefix = [](const GitIndexEntry* arr, size_t n, const char* p) -> bool {
            for (const char* s = p; (s = strchr(s, '/')) != nullptr; s++) {
                char pref[Git::MAX_PATH_LEN];
                size_t len = (size_t)(s - p);
                if (len == 0 || len >= sizeof(pref)) continue;
                memcpy(pref, p, len);
                pref[len] = '\0';
                if (merge_find_path(arr, n, pref)) return true;
            }
            return false;
        };

        // Path is a child under a file on the other side → keep this side's entry clean
        // (the D/F conflict is recorded at the file path itself).
        if (te && !oe && tree_has_file_prefix(ours, oc, path)) {
            MergePlanEntry e = {};
            strcpy_s(e.path, path);
            e.kind = MergePlanKind::Clean;
            e.mode_result = te->mode;
            strcpy_s(e.sha_result, te->sha);
            e.mode_theirs = te->mode;
            strcpy_s(e.sha_theirs, te->sha);
            if (!plan->push(e)) goto oom;
            goto next_path;
        }
        if (oe && !te && tree_has_file_prefix(theirs, tc, path)) {
            MergePlanEntry e = {};
            strcpy_s(e.path, path);
            e.kind = MergePlanKind::Clean;
            e.mode_result = oe->mode;
            strcpy_s(e.sha_result, oe->sha);
            e.mode_ours = oe->mode;
            strcpy_s(e.sha_ours, oe->sha);
            if (!plan->push(e)) goto oom;
            goto next_path;
        }

        // File on one side, directory (children) on the other → DirectoryFile conflict
        {
            bool ours_file_theirs_dir = oe && !merge_tree_has_child_under(ours, oc, path) &&
                                        merge_tree_has_child_under(theirs, tc, path);
            bool theirs_file_ours_dir = te && !merge_tree_has_child_under(theirs, tc, path) &&
                                        merge_tree_has_child_under(ours, oc, path);
            if (ours_file_theirs_dir || theirs_file_ours_dir) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::DirectoryFile;
                if (be) { e.mode_base = be->mode; strcpy_s(e.sha_base, be->sha); }
                if (ours_file_theirs_dir) {
                    e.mode_ours = oe->mode;
                    strcpy_s(e.sha_ours, oe->sha);
                    e.mode_result = oe->mode;
                    strcpy_s(e.sha_result, oe->sha);
                    merge_make_unique_path(path, "HEAD", e.worktree_alt_path, sizeof(e.worktree_alt_path));
                }
                if (theirs_file_ours_dir) {
                    e.mode_theirs = te->mode;
                    strcpy_s(e.sha_theirs, te->sha);
                    e.mode_result = te->mode;
                    strcpy_s(e.sha_result, te->sha);
                    merge_make_unique_path(path, theirs_label, e.worktree_alt_path,
                                          sizeof(e.worktree_alt_path));
                }
                if (!plan->push(e)) goto oom;
                goto next_path;
            }
        }

        // NTFS case clash: same path already planned with different casing
        for (size_t k = 0; k < plan->count; k++) {
            if (merge_path_iequal(plan->entries[k].path, path) &&
                strcmp(plan->entries[k].path, path) != 0) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::CaseClash;
                if (oe) { e.mode_ours = oe->mode; strcpy_s(e.sha_ours, oe->sha); }
                if (te) { e.mode_theirs = te->mode; strcpy_s(e.sha_theirs, te->sha); }
                if (be) { e.mode_base = be->mode; strcpy_s(e.sha_base, be->sha); }
                e.worktree_use_ours = true;
                plan->push(e);
                goto next_path;
            }
        }

        {
            uint32_t bm = be ? be->mode : 0, om = oe ? oe->mode : 0, tm = te ? te->mode : 0;
            const char* bs = be ? be->sha : "";
            const char* os = oe ? oe->sha : "";
            const char* ts = te ? te->sha : "";

            bool base_git = be && be->mode == Git::MODE_GITLINK;
            bool ours_git = oe && oe->mode == Git::MODE_GITLINK;
            bool theirs_git = te && te->mode == Git::MODE_GITLINK;
            if (base_git || ours_git || theirs_git) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.mode_base = bm; e.mode_ours = om; e.mode_theirs = tm;
                if (be) strcpy_s(e.sha_base, bs);
                if (oe) strcpy_s(e.sha_ours, os);
                if (te) strcpy_s(e.sha_theirs, ts);
                if ((!oe && !te) ||
                    (oe && te && strcmp(os, ts) == 0 && om == tm)) {
                    e.kind = MergePlanKind::Clean;
                    e.mode_result = oe ? om : tm;
                    strcpy_s(e.sha_result, oe ? os : ts);
                } else if (oe && !te && be && strcmp(os, bs) == 0) {
                    e.kind = MergePlanKind::Delete;
                    e.worktree_delete = true;
                } else if (te && !oe && be && strcmp(ts, bs) == 0) {
                    e.kind = MergePlanKind::Delete;
                    e.worktree_delete = true;
                } else if (oe && !te) {
                    e.kind = MergePlanKind::Clean;
                    e.mode_result = om; strcpy_s(e.sha_result, os);
                } else if (te && !oe) {
                    e.kind = MergePlanKind::Clean;
                    e.mode_result = tm; strcpy_s(e.sha_result, ts);
                } else {
                    e.kind = MergePlanKind::Conflict;
                    e.conflict_kind = MergeConflictKind::Gitlink;
                }
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            // Unchanged all sides or only one side
            auto same = [](const char* a, const char* b, bool ha, bool hb) {
                if (!ha && !hb) return true;
                if (!ha || !hb) return false;
                return strcmp(a, b) == 0;
            };

            if (same(os, ts, !!oe, !!te) && same(om ? "x" : "", tm ? "x" : "", true, true) &&
                oe && te && om == tm) {
                // both present equal
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Clean;
                e.mode_result = om;
                strcpy_s(e.sha_result, os);
                e.mode_base = bm; e.mode_ours = om; e.mode_theirs = tm;
                if (be) strcpy_s(e.sha_base, bs);
                strcpy_s(e.sha_ours, os); strcpy_s(e.sha_theirs, ts);
                // skip if also equals base (no change to apply) — still stage 0 same as ours
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            // Only ours changed from base
            if (oe && te && be && strcmp(os, bs) != 0 && strcmp(ts, bs) == 0 && om == bm ||
                (oe && te && !be && false)) {
                // fallthrough careful
            }

            bool ours_changed = false, theirs_changed = false;
            if (!be) {
                ours_changed = !!oe;
                theirs_changed = !!te;
            } else {
                ours_changed = !oe || strcmp(os, bs) != 0 || om != bm;
                theirs_changed = !te || strcmp(ts, bs) != 0 || tm != bm;
                if (!oe) ours_changed = true; // deleted
                if (!te) theirs_changed = true;
            }

            if (!ours_changed && !theirs_changed) {
                // identical to base on both — keep ours/base
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Clean;
                e.mode_result = be ? bm : (oe ? om : tm);
                strcpy_s(e.sha_result, be ? bs : (oe ? os : ts));
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            if (ours_changed && !theirs_changed) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                if (!oe) {
                    e.kind = MergePlanKind::Delete;
                    e.worktree_delete = true;
                } else {
                    e.kind = MergePlanKind::Clean;
                    e.mode_result = om;
                    strcpy_s(e.sha_result, os);
                }
                e.mode_base = bm; e.mode_ours = om; e.mode_theirs = tm;
                if (be) strcpy_s(e.sha_base, bs);
                if (oe) strcpy_s(e.sha_ours, os);
                if (te) strcpy_s(e.sha_theirs, ts);
                if (!plan->push(e)) goto oom;
                goto next_path;
            }
            if (theirs_changed && !ours_changed) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                if (!te) {
                    e.kind = MergePlanKind::Delete;
                    e.worktree_delete = true;
                } else {
                    e.kind = MergePlanKind::Clean;
                    e.mode_result = tm;
                    strcpy_s(e.sha_result, ts);
                }
                e.mode_base = bm; e.mode_ours = om; e.mode_theirs = tm;
                if (be) strcpy_s(e.sha_base, bs);
                if (oe) strcpy_s(e.sha_ours, os);
                if (te) strcpy_s(e.sha_theirs, ts);
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            // Both changed
            if (!oe && !te) {
                // both deleted
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Delete;
                e.worktree_delete = true;
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            if (!oe && te) {
                // modify/delete: ours deleted, theirs modified (or added)
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::ModifyDelete;
                e.mode_base = bm; e.mode_theirs = tm;
                if (be) strcpy_s(e.sha_base, bs);
                strcpy_s(e.sha_theirs, ts);
                e.worktree_use_theirs = true;
                e.mode_result = tm;
                strcpy_s(e.sha_result, ts);
                if (!plan->push(e)) goto oom;
                goto next_path;
            }
            if (oe && !te) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Conflict;
                e.conflict_kind = MergeConflictKind::ModifyDelete;
                e.mode_base = bm; e.mode_ours = om;
                if (be) strcpy_s(e.sha_base, bs);
                strcpy_s(e.sha_ours, os);
                e.worktree_use_ours = true;
                e.mode_result = om;
                strcpy_s(e.sha_result, os);
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            // Both present, both changed
            if (oe && te && strcmp(os, ts) == 0 && om == tm) {
                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.kind = MergePlanKind::Clean;
                e.mode_result = om;
                strcpy_s(e.sha_result, os);
                if (!plan->push(e)) goto oom;
                goto next_path;
            }

            // Content merge
            {
                size_t bsz = 0, osz = 0, tsz = 0;
                char* bd = be ? git_read_blob(repo, bs, &bsz) : nullptr;
                char* od = git_read_blob(repo, os, &osz);
                char* td = git_read_blob(repo, ts, &tsz);
                if (!od || !td) {
                    delete[] bd; delete[] od; delete[] td;
                    goto oom;
                }

                char* merged = nullptr;
                size_t msz = 0;
                bool had_conflict = false;
                if (!merge_content_three_way(bd, bsz, od, osz, td, tsz, theirs_label,
                                            &merged, &msz, &had_conflict)) {
                    delete[] bd; delete[] od; delete[] td;
                    goto oom;
                }

                MergePlanEntry e = {};
                strcpy_s(e.path, path);
                e.mode_base = bm; e.mode_ours = om; e.mode_theirs = tm;
                if (be) strcpy_s(e.sha_base, bs);
                strcpy_s(e.sha_ours, os);
                strcpy_s(e.sha_theirs, ts);
                e.mode_result = om;  // prefer ours mode on conflict; clean uses om if same mode

                if (had_conflict) {
                    e.kind = MergePlanKind::Conflict;
                    if (merge_is_binary(od, osz) || merge_is_binary(td, tsz)) {
                        e.conflict_kind = MergeConflictKind::Binary;
                    } else if (!be) {
                        e.conflict_kind = MergeConflictKind::AddAdd;
                    } else {
                        e.conflict_kind = MergeConflictKind::Content;
                    }
                    e.worktree_is_markers = (e.conflict_kind == MergeConflictKind::Content ||
                                             e.conflict_kind == MergeConflictKind::AddAdd);
                    e.worktree_use_ours = (e.conflict_kind == MergeConflictKind::Binary);
                    // Store merged (markers or ours) as blob for apply
                    if (!git_write_object(repo, GitObjectType::Blob, merged, msz, e.sha_result)) {
                        delete[] merged; delete[] bd; delete[] od; delete[] td;
                        goto oom;
                    }
                } else {
                    e.kind = MergePlanKind::Clean;
                    if (om != tm) {
                        // mode conflict with same content — take ours mode if content clean
                        e.mode_result = om;
                    }
                    if (!git_write_object(repo, GitObjectType::Blob, merged, msz, e.sha_result)) {
                        delete[] merged; delete[] bd; delete[] od; delete[] td;
                        goto oom;
                    }
                }
                delete[] merged;
                delete[] bd; delete[] od; delete[] td;
                if (!plan->push(e)) goto oom;
            }
        }
    next_path:
        continue;
    }

    // Exact-SHA rename detection / conflict matrix (post-pass on flat trees)
    if (!merge_apply_exact_sha_renames(repo, base, bc, ours, oc, theirs, tc, theirs_label, plan)) {
        delete[] base; delete[] ours; delete[] theirs;
        plan->free_plan();
        return false;
    }

    delete[] base;
    delete[] ours;
    delete[] theirs;
    return true;

oom:
    delete[] base;
    delete[] ours;
    delete[] theirs;
    plan->free_plan();
    return false;
}

// ============================================================================
// Apply helpers
// ============================================================================

static bool merge_write_blob_to_worktree(GitRepository* repo, const char* path,
                                         const char* sha, uint32_t mode) {
    if (!git_is_safe_relative_path(path)) return false;
    if (mode == Git::MODE_GITLINK) return true;

    size_t size = 0;
    char* data = git_read_blob(repo, sha, &size);
    if (!data && size != 0) return false;

    wchar_t wpath[Git::MAX_PATH_LEN];
    if (!git_make_worktree_path(repo, path, wpath, Git::MAX_PATH_LEN)) {
        delete[] data;
        return false;
    }
    wchar_t root[Git::MAX_PATH_LEN];
    utf8_to_wide_n(repo->path, root, Git::MAX_PATH_LEN);
    if (!git_ensure_worktree_parent_dirs(wpath, root)) {
        delete[] data;
        return false;
    }
    bool ok = write_file_atomic(wpath, data ? data : "", size);
    delete[] data;
    return ok;
}

static bool merge_delete_worktree_path(GitRepository* repo, const char* path) {
    wchar_t wpath[Git::MAX_PATH_LEN];
    if (!git_make_worktree_path(repo, path, wpath, Git::MAX_PATH_LEN)) return false;
    DeleteFileW(wpath);
    return true;
}

static bool merge_index_append(GitIndexFull* index, const char* path, uint32_t mode,
                               const char* sha, uint8_t stage) {
    if (index->entry_count >= index->capacity) {
        size_t nc = index->capacity == 0 ? 64 : index->capacity * 2;
        GitIndexEntryFull* n = new (std::nothrow) GitIndexEntryFull[nc];
        if (!n) return false;
        if (index->entries) {
            memcpy(n, index->entries, index->entry_count * sizeof(GitIndexEntryFull));
            delete[] index->entries;
        }
        index->entries = n;
        index->capacity = nc;
    }
    GitIndexEntryFull* e = &index->entries[index->entry_count++];
    memset(e, 0, sizeof(*e));
    strcpy_s(e->path, path);
    strcpy_s(e->sha, sha);
    e->mode = mode ? mode : Git::MODE_FILE;
    e->stage = stage;
    return true;
}

static void merge_progress(const MergeOptions* opt, MergeProgress* prog, MergePhase phase,
                           size_t done, size_t total) {
    if (!prog) return;
    prog->phase.store(phase);
    prog->files_done.store(done);
    prog->files_total.store(total);
    prog->generation.fetch_add(1);
    if (opt && opt->progress_callback) {
        opt->progress_callback(prog, opt->progress_user_data);
    }
}

static bool merge_untracked_would_overwrite(GitRepository* repo, const MergePlan* plan) {
    // If plan creates a path that is untracked in worktree and not in ours tree cleanly...
    // Simplified: if worktree has untracked file at path we write and path not in current index stage0
    GitIndexFull index = {};
    if (!git_index_open_full(repo, &index)) return true; // fail safe

    for (size_t i = 0; i < plan->count; i++) {
        const MergePlanEntry& e = plan->entries[i];
        if (e.kind == MergePlanKind::Delete) continue;
        if (e.kind == MergePlanKind::Clean && e.sha_result[0] == '\0') continue;

        const char* check_path = e.worktree_alt_path[0] ? e.worktree_alt_path : e.path;

        // Exists in index?
        bool in_index = false;
        for (size_t j = 0; j < index.entry_count; j++) {
            if (strcmp(index.entries[j].path, e.path) == 0) { in_index = true; break; }
        }
        if (in_index) continue;

        wchar_t wpath[Git::MAX_PATH_LEN];
        if (!git_make_worktree_path(repo, check_path, wpath, Git::MAX_PATH_LEN)) continue;
        if (GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) {
            git_index_close_full(&index);
            return true;
        }
    }
    git_index_close_full(&index);
    return false;
}

// ---------------------------------------------------------------------------
// Recursive multi-base → virtual base tree (ODB only)
// ---------------------------------------------------------------------------

static bool merge_plan_to_tree(GitRepository* repo, const MergePlan* plan, char* out_tree_sha) {
    if (!repo || !plan || !out_tree_sha) return false;

    size_t n = 0;
    for (size_t i = 0; i < plan->count; i++) {
        const MergePlanEntry& e = plan->entries[i];
        if (e.kind == MergePlanKind::Delete) continue;
        if (e.kind == MergePlanKind::Clean && e.sha_result[0] == '\0') continue;
        // Virtual merge absorbs conflicts as clean blobs (sha_result / ours / theirs)
        if (e.kind == MergePlanKind::Conflict &&
            e.sha_result[0] == '\0' && e.sha_ours[0] == '\0' && e.sha_theirs[0] == '\0') {
            continue;
        }
        n++;
    }

    if (n == 0) {
        return git_write_object(repo, GitObjectType::Tree, "", 0, out_tree_sha);
    }

    GitIndexEntryFull* entries = new (std::nothrow) GitIndexEntryFull[n];
    if (!entries) return false;
    size_t w = 0;
    for (size_t i = 0; i < plan->count; i++) {
        const MergePlanEntry& e = plan->entries[i];
        if (e.kind == MergePlanKind::Delete) continue;

        const char* sha = nullptr;
        uint32_t mode = 0;
        if (e.kind == MergePlanKind::Clean) {
            if (e.sha_result[0] == '\0') continue;
            sha = e.sha_result;
            mode = e.mode_result ? e.mode_result : Git::MODE_FILE;
        } else {
            // Absorb conflict into virtual tree
            if (e.sha_result[0]) { sha = e.sha_result; mode = e.mode_result ? e.mode_result :
                (e.mode_ours ? e.mode_ours : (e.mode_theirs ? e.mode_theirs : Git::MODE_FILE)); }
            else if (e.sha_ours[0]) { sha = e.sha_ours; mode = e.mode_ours ? e.mode_ours : Git::MODE_FILE; }
            else if (e.sha_theirs[0]) { sha = e.sha_theirs; mode = e.mode_theirs ? e.mode_theirs : Git::MODE_FILE; }
            else continue;
        }
        memset(&entries[w], 0, sizeof(entries[w]));
        strcpy_s(entries[w].path, e.path);
        strcpy_s(entries[w].sha, sha);
        entries[w].mode = mode;
        entries[w].stage = 0;
        w++;
    }

    bool ok = git_write_tree_from_entries(repo, entries, w, out_tree_sha);
    delete[] entries;
    return ok;
}

static bool merge_write_virtual_commit(GitRepository* repo, const char* tree_sha,
                                       const char* parent_a, const char* parent_b,
                                       char* out_commit_sha) {
    const char* parents[2] = { parent_a, parent_b };
    return git_commit_create_multi(repo, tree_sha, parents, 2,
                                   "GitSmarter", "gitsmarter@local",
                                   "GitSmarter", "gitsmarter@local",
                                   "Virtual merge base\n", out_commit_sha, 0);
}

// Forward decl for mutual recursion
static bool merge_recursive_bases_to_tree(GitRepository* repo,
                                          char (*base_shas)[Git::SHA1_HEX_SIZE + 1], size_t count,
                                          int depth, char* out_tree_sha,
                                          char* err, size_t err_size);

static bool merge_two_commits_to_virtual_tree(GitRepository* repo,
                                              const char* a_sha, const char* b_sha,
                                              int depth, char* out_tree_sha,
                                              char* err, size_t err_size) {
    if (!repo || !a_sha || !b_sha || !out_tree_sha) return false;
    if (depth > 32) {
        if (err) snprintf(err, err_size, "Recursive merge base depth exceeded");
        return false;
    }
    if (strcmp(a_sha, b_sha) == 0) {
        GitCommit c = {};
        if (!git_read_commit(repo, a_sha, &c)) return false;
        strcpy_s(out_tree_sha, 41, c.tree_sha);
        return true;
    }

    MergeBaseSet mb = {};
    if (!git_merge_bases(repo, a_sha, b_sha, &mb)) {
        if (err) snprintf(err, err_size, "merge-base failed during recursive base");
        return false;
    }

    char base_tree[41] = {};
    if (mb.count == 0) {
        if (!git_write_object(repo, GitObjectType::Tree, "", 0, base_tree)) {
            git_merge_base_set_free(&mb);
            return false;
        }
    } else if (mb.count == 1) {
        GitCommit bc = {};
        if (!git_read_commit(repo, mb.shas[0], &bc)) {
            git_merge_base_set_free(&mb);
            return false;
        }
        strcpy_s(base_tree, bc.tree_sha);
    } else {
        if (!merge_recursive_bases_to_tree(repo, mb.shas, mb.count, depth + 1,
                                           base_tree, err, err_size)) {
            git_merge_base_set_free(&mb);
            return false;
        }
    }
    git_merge_base_set_free(&mb);

    GitCommit ca = {}, cb = {};
    if (!git_read_commit(repo, a_sha, &ca) || !git_read_commit(repo, b_sha, &cb)) {
        if (err) snprintf(err, err_size, "Could not read commits for virtual base");
        return false;
    }

    MergePlan plan;
    if (!merge_build_plan(repo, base_tree, ca.tree_sha, cb.tree_sha, "virtual", &plan)) {
        if (err) snprintf(err, err_size, "Virtual three-way plan failed");
        return false;
    }
    bool ok = merge_plan_to_tree(repo, &plan, out_tree_sha);
    plan.free_plan();
    return ok;
}

static bool merge_recursive_bases_to_tree(GitRepository* repo,
                                          char (*base_shas)[Git::SHA1_HEX_SIZE + 1], size_t count,
                                          int depth, char* out_tree_sha,
                                          char* err, size_t err_size) {
    if (!repo || !base_shas || !out_tree_sha || count == 0) return false;
    if (depth > 32) {
        if (err) snprintf(err, err_size, "Recursive merge base depth exceeded");
        return false;
    }
    if (count == 1) {
        GitCommit c = {};
        if (!git_read_commit(repo, base_shas[0], &c)) return false;
        strcpy_s(out_tree_sha, 41, c.tree_sha);
        return true;
    }

    // Left-fold: merge bases[0] with bases[1] → virtual commit, then with rest
    char virt_tree[41] = {};
    if (!merge_two_commits_to_virtual_tree(repo, base_shas[0], base_shas[1], depth,
                                           virt_tree, err, err_size)) {
        return false;
    }
    if (count == 2) {
        strcpy_s(out_tree_sha, 41, virt_tree);
        return true;
    }

    char virt_commit[41] = {};
    if (!merge_write_virtual_commit(repo, virt_tree, base_shas[0], base_shas[1], virt_commit)) {
        if (err) snprintf(err, err_size, "Could not write virtual merge-base commit");
        return false;
    }

    // next set: virt_commit + bases[2..]
    using ShaHex = char[Git::SHA1_HEX_SIZE + 1];
    ShaHex* next = new (std::nothrow) ShaHex[count - 1];
    if (!next) return false;
    strcpy_s(next[0], virt_commit);
    for (size_t i = 2; i < count; i++) {
        strcpy_s(next[i - 1], base_shas[i]);
    }
    bool ok = merge_recursive_bases_to_tree(repo, next, count - 1, depth + 1,
                                            out_tree_sha, err, err_size);
    delete[] next;
    return ok;
}

// ============================================================================
// Public: git_merge
// ============================================================================

bool git_merge(GitRepository* repo, const char* theirs_commit_sha,
               const MergeOptions* options, MergeResult* result) {
    if (!result) return false;
    memset(result, 0, sizeof(MergeResult));
    result->outcome = MergeOutcome::Failed;

    if (!repo || !repo->is_valid || !theirs_commit_sha || !theirs_commit_sha[0]) {
        snprintf(result->error_message, sizeof(result->error_message), "Invalid arguments");
        return false;
    }
    if (repo->head_detached) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "Cannot merge in detached HEAD state");
        return false;
    }
    if (git_merge_in_progress(repo)) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "Merge already in progress");
        return false;
    }
    if (!git_workdir_is_clean(repo)) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "Working tree has uncommitted changes");
        return false;
    }

    MergeOptions default_opts = {};
    const MergeOptions* opt = options ? options : &default_opts;
    MergeProgress prog;
    merge_progress(opt, &prog, MergePhase::Preparing, 0, 0);

    // Load commits
    GitCommit ours_c = {}, theirs_c = {};
    if (!git_read_commit(repo, repo->head_sha, &ours_c)) {
        snprintf(result->error_message, sizeof(result->error_message), "Could not read HEAD");
        return false;
    }
    if (!git_read_commit(repo, theirs_commit_sha, &theirs_c)) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "Could not read theirs commit %.7s", theirs_commit_sha);
        return false;
    }

    merge_progress(opt, &prog, MergePhase::FindingBase, 0, 0);

    MergeBaseSet bases = {};
    if (!git_merge_bases(repo, repo->head_sha, theirs_commit_sha, &bases)) {
        snprintf(result->error_message, sizeof(result->error_message), "Merge-base failed");
        return false;
    }
    if (bases.count == 0) {
        git_merge_base_set_free(&bases);
        snprintf(result->error_message, sizeof(result->error_message),
                 "Refusing to merge unrelated histories");
        return false;
    }

    char base_tree_sha[41] = {};
    char base_sha[41] = {};  // single-base commit (for FF / up-to-date checks)
    bool used_virtual_base = false;

    if (bases.count == 1) {
        strcpy_s(base_sha, bases.shas[0]);
        GitCommit base_c0 = {};
        if (!git_read_commit(repo, base_sha, &base_c0)) {
            git_merge_base_set_free(&bases);
            snprintf(result->error_message, sizeof(result->error_message),
                     "Could not read merge base");
            return false;
        }
        strcpy_s(base_tree_sha, base_c0.tree_sha);
    } else {
        // Recursive virtual-base merge for criss-cross (multiple merge bases)
        merge_progress(opt, &prog, MergePhase::FindingBase, 0, 0);
        char rec_err[256] = {};
        if (!merge_recursive_bases_to_tree(repo, bases.shas, bases.count, 0,
                                          base_tree_sha, rec_err, sizeof(rec_err))) {
            git_merge_base_set_free(&bases);
            result->outcome = MergeOutcome::Failed;
            snprintf(result->error_message, sizeof(result->error_message),
                     "%s", rec_err[0] ? rec_err : "Recursive merge-base failed");
            return false;
        }
        used_virtual_base = true;
        // No single base commit — FF/up-to-date vs base commit do not apply
        base_sha[0] = '\0';
    }
    git_merge_base_set_free(&bases);

    // Up-to-date: base == theirs (only when we have a real single base commit)
    if (!used_virtual_base && strcmp(base_sha, theirs_commit_sha) == 0) {
        result->outcome = MergeOutcome::UpToDate;
        merge_progress(opt, &prog, MergePhase::Complete, 0, 0);
        return true;
    }

    // Fast-forward: base == ours and !no_ff
    if (!used_virtual_base && strcmp(base_sha, repo->head_sha) == 0 && !opt->no_ff) {
        merge_progress(opt, &prog, MergePhase::WritingWorktree, 0, 1);
        PullProgress pp = {};
        if (!git_checkout_tree(repo, theirs_c.tree_sha, ours_c.tree_sha, &pp)) {
            snprintf(result->error_message, sizeof(result->error_message), "Fast-forward checkout failed");
            return false;
        }
        // Rebuild index from theirs tree via temporary approach:
        // write index by reading tree
        if (!git_index_lock(repo, 5000)) {
            snprintf(result->error_message, sizeof(result->error_message), "Could not lock index");
            return false;
        }
        size_t tc = 0;
        GitIndexEntry* tree = git_read_tree_flat_alloc(repo, theirs_c.tree_sha, &tc);
        if (!tree) {
            git_index_unlock(repo);
            snprintf(result->error_message, sizeof(result->error_message), "Could not read tree");
            return false;
        }
        GitIndexFull index = {};
        index.version = 2;
        index.capacity = tc > 0 ? tc : 1;
        index.entries = new (std::nothrow) GitIndexEntryFull[index.capacity];
        if (!index.entries) {
            delete[] tree;
            git_index_unlock(repo);
            return false;
        }
        for (size_t i = 0; i < tc; i++) {
            GitIndexEntryFull* e = &index.entries[index.entry_count++];
            memset(e, 0, sizeof(*e));
            strcpy_s(e->path, tree[i].path);
            strcpy_s(e->sha, tree[i].sha);
            e->mode = tree[i].mode;
            e->stage = 0;
        }
        delete[] tree;
        if (!git_index_write(repo, &index)) {
            git_index_close_full(&index);
            git_index_unlock(repo);
            snprintf(result->error_message, sizeof(result->error_message), "Could not write index");
            return false;
        }
        git_index_close_full(&index);
        git_index_unlock(repo);

        char ref_path[Git::MAX_REF_NAME + 16];
        snprintf(ref_path, sizeof(ref_path), "refs/heads/%s", repo->head_ref);
        if (!git_ref_update_cas(repo, ref_path, repo->head_sha, theirs_commit_sha)) {
            // fallback non-CAS if missing
            if (!git_ref_update(repo, ref_path, theirs_commit_sha)) {
                snprintf(result->error_message, sizeof(result->error_message), "Could not update branch");
                return false;
            }
        }
        strcpy_s(repo->head_sha, theirs_commit_sha);
        strcpy_s(result->merge_commit_sha, theirs_commit_sha);
        result->outcome = MergeOutcome::FastForward;
        result->files_changed = (size_t)pp.files_done.load();
        merge_progress(opt, &prog, MergePhase::Complete, 1, 1);
        return true;
    }

    merge_progress(opt, &prog, MergePhase::MergingTrees, 0, 0);

    MergePlan plan;
    const char* label = opt->theirs_label[0] ? opt->theirs_label : theirs_commit_sha;
    if (!merge_build_plan(repo, base_tree_sha, ours_c.tree_sha, theirs_c.tree_sha, label, &plan)) {
        snprintf(result->error_message, sizeof(result->error_message), "Three-way merge plan failed");
        return false;
    }

    if (merge_untracked_would_overwrite(repo, &plan)) {
        plan.free_plan();
        snprintf(result->error_message, sizeof(result->error_message),
                 "Untracked working tree files would be overwritten by merge");
        return false;
    }

    // Count worktree ops for progress
    size_t total_ops = plan.count;

    // --- Crash-safe apply: ORIG_HEAD → incomplete → MERGE_* → index → worktree → complete ---
    wchar_t orig_path[Git::MAX_PATH_LEN], mh_path[Git::MAX_PATH_LEN], mm_path[Git::MAX_PATH_LEN];
    wchar_t apply_path[Git::MAX_PATH_LEN], paths_path[Git::MAX_PATH_LEN];
    merge_git_path(repo, L"ORIG_HEAD", orig_path, Git::MAX_PATH_LEN);
    merge_git_path(repo, L"MERGE_HEAD", mh_path, Git::MAX_PATH_LEN);
    merge_git_path(repo, L"MERGE_MSG", mm_path, Git::MAX_PATH_LEN);
    merge_git_path(repo, L"gitsmarter-merge-apply", apply_path, Git::MAX_PATH_LEN);
    merge_git_path(repo, L"gitsmarter-merge-paths", paths_path, Git::MAX_PATH_LEN);

    char orig_content[64];
    snprintf(orig_content, sizeof(orig_content), "%s\n", repo->head_sha);
    if (!merge_write_text(orig_path, orig_content)) {
        plan.free_plan();
        snprintf(result->error_message, sizeof(result->error_message), "Could not write ORIG_HEAD");
        return false;
    }
    if (merge_test_crash_here(1, result, "after ORIG_HEAD")) {
        plan.free_plan();
        return false;
    }
    if (!merge_write_text(apply_path, "incomplete\n")) {
        plan.free_plan();
        merge_clear_state_files(repo);
        snprintf(result->error_message, sizeof(result->error_message), "Could not write apply journal");
        return false;
    }
    if (merge_test_crash_here(2, result, "after incomplete journal")) {
        plan.free_plan();
        return false;
    }

    // Journal touched paths
    {
        size_t jcap = plan.count * (Git::MAX_PATH_LEN + 2) + 8;
        char* journal = new (std::nothrow) char[jcap];
        if (!journal) {
            plan.free_plan();
            merge_clear_state_files(repo);
            return false;
        }
        size_t jlen = 0;
        for (size_t i = 0; i < plan.count; i++) {
            int n = snprintf(journal + jlen, jcap - jlen, "%s\n", plan.entries[i].path);
            if (n > 0) jlen += (size_t)n;
        }
        write_file_atomic_durable(paths_path, journal, jlen);
        delete[] journal;
    }

    char mh_content[64];
    snprintf(mh_content, sizeof(mh_content), "%s\n", theirs_commit_sha);
    if (!merge_write_text(mh_path, mh_content)) {
        plan.free_plan();
        merge_clear_state_files(repo);
        snprintf(result->error_message, sizeof(result->error_message), "Could not write MERGE_HEAD");
        return false;
    }
    if (merge_test_crash_here(3, result, "after MERGE_HEAD")) {
        plan.free_plan();
        return false;
    }

    // MERGE_MSG
    {
        char msg[4096];
        if (opt->theirs_label[0]) {
            snprintf(msg, sizeof(msg), "Merge branch '%s' into %s\n",
                     opt->theirs_label, repo->head_ref);
        } else {
            snprintf(msg, sizeof(msg), "Merge commit '%.7s' into %s\n",
                     theirs_commit_sha, repo->head_ref);
        }
        if (plan.conflict_count > 0) {
            size_t mlen = strlen(msg);
            snprintf(msg + mlen, sizeof(msg) - mlen, "\n# Conflicts:\n");
            mlen = strlen(msg);
            for (size_t i = 0; i < plan.count && mlen + 300 < sizeof(msg); i++) {
                if (plan.entries[i].kind != MergePlanKind::Conflict) continue;
                int n = snprintf(msg + mlen, sizeof(msg) - mlen, "#\t%s\n", plan.entries[i].path);
                if (n > 0) mlen += (size_t)n;
            }
        }
        merge_write_text(mm_path, msg);
    }

    // Build and write index first
    merge_progress(opt, &prog, MergePhase::WritingIndex, 0, total_ops);
    if (!git_index_lock(repo, 5000)) {
        plan.free_plan();
        merge_clear_state_files(repo);
        snprintf(result->error_message, sizeof(result->error_message), "Could not lock index");
        return false;
    }

    GitIndexFull index = {};
    index.version = 2;
    index.capacity = plan.count * 3 + 8;
    index.entries = new (std::nothrow) GitIndexEntryFull[index.capacity];
    if (!index.entries) {
        git_index_unlock(repo);
        plan.free_plan();
        merge_clear_state_files(repo);
        return false;
    }

    for (size_t i = 0; i < plan.count; i++) {
        const MergePlanEntry& e = plan.entries[i];
        if (e.kind == MergePlanKind::Delete) {
            // no stage-0 entry
            continue;
        }
        if (e.kind == MergePlanKind::Clean) {
            if (!merge_index_append(&index, e.path, e.mode_result, e.sha_result, 0)) {
                git_index_close_full(&index);
                git_index_unlock(repo);
                plan.free_plan();
                merge_clear_state_files(repo);
                return false;
            }
            continue;
        }
        // Conflict stages 1/2/3
        if (e.sha_base[0]) {
            merge_index_append(&index, e.path, e.mode_base ? e.mode_base : Git::MODE_FILE, e.sha_base, 1);
        }
        if (e.sha_ours[0]) {
            merge_index_append(&index, e.path, e.mode_ours ? e.mode_ours : Git::MODE_FILE, e.sha_ours, 2);
        }
        if (e.sha_theirs[0]) {
            merge_index_append(&index, e.path, e.mode_theirs ? e.mode_theirs : Git::MODE_FILE, e.sha_theirs, 3);
        }
    }

    // Sort path then stage
    if (index.entry_count > 1) {
        qsort(index.entries, index.entry_count, sizeof(GitIndexEntryFull), merge_index_path_stage_cmp);
    }

    if (!git_index_write(repo, &index)) {
        git_index_close_full(&index);
        git_index_unlock(repo);
        plan.free_plan();
        merge_clear_state_files(repo);
        snprintf(result->error_message, sizeof(result->error_message), "Could not write index");
        return false;
    }
    git_index_close_full(&index);
    git_index_unlock(repo);

    if (merge_test_crash_here(4, result, "after index write")) {
        plan.free_plan();
        return false;
    }

    // Worktree apply
    merge_progress(opt, &prog, MergePhase::WritingWorktree, 0, total_ops);
    for (size_t i = 0; i < plan.count; i++) {
        if (i == 0 && merge_test_crash_here(5, result, "mid-worktree")) {
            plan.free_plan();
            return false;
        }
        const MergePlanEntry& e = plan.entries[i];
        if (e.worktree_delete || e.kind == MergePlanKind::Delete) {
            merge_delete_worktree_path(repo, e.path);
        } else if (e.sha_result[0]) {
            uint32_t mode = e.mode_result ? e.mode_result :
                (e.mode_ours ? e.mode_ours : (e.mode_theirs ? e.mode_theirs : Git::MODE_FILE));
            const char* write_path = e.worktree_alt_path[0] ? e.worktree_alt_path : e.path;
            // D/F: clear the file-at-path so directory children can be created underneath
            if (e.worktree_alt_path[0] &&
                e.conflict_kind == MergeConflictKind::DirectoryFile) {
                merge_delete_worktree_path(repo, e.path);
            }
            if (!merge_write_blob_to_worktree(repo, write_path, e.sha_result, mode)) {
                // Leave incomplete for abort recovery
                plan.free_plan();
                snprintf(result->error_message, sizeof(result->error_message),
                         "Failed writing worktree file: %s (merge incomplete — Abort to recover)",
                         write_path);
                return false;
            }
        }
        merge_progress(opt, &prog, MergePhase::WritingWorktree, i + 1, total_ops);
    }

    // Mark apply complete
    merge_write_text(apply_path, "complete\n");

    result->conflict_count = plan.conflict_count;
    result->files_changed = plan.count;

    if (plan.conflict_count > 0) {
        result->outcome = MergeOutcome::Conflicts;
        plan.free_plan();
        merge_progress(opt, &prog, MergePhase::Complete, total_ops, total_ops);
        return true;  // success with conflicts
    }

    if (merge_test_crash_here(6, result, "after journal complete")) {
        plan.free_plan();
        return false;
    }

    // Clean merge commit
    merge_progress(opt, &prog, MergePhase::CreatingCommit, 0, 1);
    char tree_sha[41] = {};
    if (!git_write_tree_from_index(repo, tree_sha)) {
        plan.free_plan();
        snprintf(result->error_message, sizeof(result->error_message),
                 "write-tree failed after clean merge");
        return false;
    }

    GitConfig config = {};
    if (!git_config_load(repo, &config)) {
        plan.free_plan();
        snprintf(result->error_message, sizeof(result->error_message), "Could not load git config");
        return false;
    }

    char msg[4096] = {};
    git_merge_read_msg(repo, msg, sizeof(msg));
    if (!msg[0]) {
        snprintf(msg, sizeof(msg), "Merge branch '%s'\n", label);
    }

    const char* parents[2] = { repo->head_sha, theirs_commit_sha };
    char commit_sha[41] = {};
    if (!git_commit_create_multi(repo, tree_sha, parents, 2,
                                 config.user_name, config.user_email,
                                 config.user_name, config.user_email,
                                 msg, commit_sha, -1)) {
        plan.free_plan();
        snprintf(result->error_message, sizeof(result->error_message), "Could not create merge commit");
        return false;
    }

    if (merge_test_crash_here(7, result, "after commit before ref")) {
        // Commit object exists in ODB but ref/state not updated — no bogus merge on branch
        plan.free_plan();
        return false;
    }

    char ref_path[Git::MAX_REF_NAME + 16];
    snprintf(ref_path, sizeof(ref_path), "refs/heads/%s", repo->head_ref);
    if (!git_ref_update_cas(repo, ref_path, repo->head_sha, commit_sha)) {
        if (!git_ref_update(repo, ref_path, commit_sha)) {
            plan.free_plan();
            snprintf(result->error_message, sizeof(result->error_message),
                     "Could not update branch (CAS failed)");
            return false;
        }
    }
    strcpy_s(repo->head_sha, commit_sha);
    strcpy_s(result->merge_commit_sha, commit_sha);
    merge_clear_state_files(repo);

    result->outcome = MergeOutcome::CleanMerge;
    plan.free_plan();
    merge_progress(opt, &prog, MergePhase::Complete, 1, 1);
    return true;
}

// ============================================================================
// High-level conflict resolution (locks index)
// ============================================================================

bool git_merge_resolve_stage(GitRepository* repo, const char* path, uint8_t stage) {
    if (!repo || !path || stage < 1 || stage > 3) return false;
    if (!git_index_lock(repo, 3000)) return false;
    GitIndexFull index = {};
    bool ok = false;
    if (git_index_open_full(repo, &index)) {
        ok = git_index_resolve_stage(repo, &index, path, stage);
        if (ok) ok = git_index_write(repo, &index);
        git_index_close_full(&index);
    }
    git_index_unlock(repo);
    return ok;
}

bool git_merge_resolve_mark(GitRepository* repo, const char* path) {
    if (!repo || !path) return false;
    if (!git_index_lock(repo, 3000)) return false;
    GitIndexFull index = {};
    bool ok = false;
    if (git_index_open_full(repo, &index)) {
        ok = git_index_resolve_content(repo, &index, path, 0);
        if (ok) ok = git_index_write(repo, &index);
        git_index_close_full(&index);
    }
    git_index_unlock(repo);
    return ok;
}

bool git_merge_resolve_delete(GitRepository* repo, const char* path) {
    if (!repo || !path) return false;
    if (!git_index_lock(repo, 3000)) return false;
    GitIndexFull index = {};
    bool ok = false;
    if (git_index_open_full(repo, &index)) {
        ok = git_index_resolve_delete(repo, &index, path);
        if (ok) ok = git_index_write(repo, &index);
        git_index_close_full(&index);
    }
    git_index_unlock(repo);
    return ok;
}

bool git_merge_continue(GitRepository* repo, const char* message, MergeResult* result) {
    if (!result) return false;
    memset(result, 0, sizeof(MergeResult));
    result->outcome = MergeOutcome::Failed;

    if (!repo || !repo->is_valid) {
        snprintf(result->error_message, sizeof(result->error_message), "Invalid repository");
        return false;
    }
    if (!git_merge_in_progress(repo)) {
        snprintf(result->error_message, sizeof(result->error_message), "No merge in progress");
        return false;
    }
    if (!git_merge_apply_complete(repo)) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "Merge apply incomplete — Abort and retry");
        return false;
    }
    size_t conflicts = git_merge_conflict_count(repo);
    if (conflicts > 0) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "%zu files still unmerged", conflicts);
        result->conflict_count = conflicts;
        return false;
    }

    wchar_t mh_path[Git::MAX_PATH_LEN];
    merge_git_path(repo, L"MERGE_HEAD", mh_path, Git::MAX_PATH_LEN);
    char theirs[64] = {};
    if (!merge_read_text(mh_path, theirs, sizeof(theirs))) {
        snprintf(result->error_message, sizeof(result->error_message), "Could not read MERGE_HEAD");
        return false;
    }

    char msg_buf[4096] = {};
    if (message && message[0]) {
        strncpy_s(msg_buf, message, sizeof(msg_buf) - 1);
    } else {
        git_merge_read_msg(repo, msg_buf, sizeof(msg_buf));
    }
    if (!msg_buf[0]) {
        snprintf(msg_buf, sizeof(msg_buf), "Merge\n");
    }

    char tree_sha[41] = {};
    if (!git_write_tree_from_index(repo, tree_sha)) {
        snprintf(result->error_message, sizeof(result->error_message),
                 "write-tree failed (unmerged paths?)");
        return false;
    }

    GitConfig config = {};
    if (!git_config_load(repo, &config)) {
        snprintf(result->error_message, sizeof(result->error_message), "Could not load git config");
        return false;
    }

    const char* parents[2] = { repo->head_sha, theirs };
    char commit_sha[41] = {};
    if (!git_commit_create_multi(repo, tree_sha, parents, 2,
                                 config.user_name, config.user_email,
                                 config.user_name, config.user_email,
                                 msg_buf, commit_sha, -1)) {
        snprintf(result->error_message, sizeof(result->error_message), "Could not create merge commit");
        return false;
    }

    char ref_path[Git::MAX_REF_NAME + 16];
    if (repo->head_detached) {
        if (!git_ref_update(repo, "HEAD", commit_sha)) {
            snprintf(result->error_message, sizeof(result->error_message), "Could not update HEAD");
            return false;
        }
    } else {
        snprintf(ref_path, sizeof(ref_path), "refs/heads/%s", repo->head_ref);
        if (!git_ref_update_cas(repo, ref_path, repo->head_sha, commit_sha) &&
            !git_ref_update(repo, ref_path, commit_sha)) {
            snprintf(result->error_message, sizeof(result->error_message), "Could not update branch");
            return false;
        }
    }
    strcpy_s(repo->head_sha, commit_sha);
    strcpy_s(result->merge_commit_sha, commit_sha);
    merge_clear_state_files(repo);
    result->outcome = MergeOutcome::CleanMerge;
    return true;
}

bool git_merge_abort(GitRepository* repo, char* error_out, size_t error_size) {
    if (!repo || !repo->is_valid) {
        if (error_out) snprintf(error_out, error_size, "Invalid repository");
        return false;
    }
    if (!git_merge_in_progress(repo)) {
        if (error_out) snprintf(error_out, error_size, "No merge in progress");
        return false;
    }

    wchar_t orig_path[Git::MAX_PATH_LEN], paths_path[Git::MAX_PATH_LEN];
    merge_git_path(repo, L"ORIG_HEAD", orig_path, Git::MAX_PATH_LEN);
    merge_git_path(repo, L"gitsmarter-merge-paths", paths_path, Git::MAX_PATH_LEN);

    char orig_sha[64] = {};
    if (!merge_read_text(orig_path, orig_sha, sizeof(orig_sha)) || strlen(orig_sha) != 40) {
        if (error_out) snprintf(error_out, error_size, "Could not read ORIG_HEAD");
        return false;
    }

    GitCommit orig = {};
    if (!git_read_commit(repo, orig_sha, &orig)) {
        if (error_out) snprintf(error_out, error_size, "Could not read ORIG_HEAD commit");
        return false;
    }

    // Force-checkout ORIG tree: write all files (old=empty so every path is written)
    PullProgress pp = {};
    if (!git_checkout_tree(repo, orig.tree_sha, nullptr, &pp)) {
        if (error_out) snprintf(error_out, error_size, "Force checkout of ORIG_HEAD failed");
        return false;
    }

    // Delete journal paths not in ORIG tree
    size_t tc = 0;
    GitIndexEntry* tree = git_read_tree_flat_alloc(repo, orig.tree_sha, &tc);
    if (tree && tc > 1) qsort(tree, tc, sizeof(GitIndexEntry), merge_path_cmp);

    HANDLE f = CreateFileW(paths_path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD sz = GetFileSize(f, nullptr);
        if (sz > 0 && sz < 32 * 1024 * 1024) {
            char* data = new (std::nothrow) char[sz + 1];
            DWORD n = 0;
            if (data && ReadFile(f, data, sz, &n, nullptr)) {
                data[n] = '\0';
                char* line = data;
                while (line && *line) {
                    char* nl = strchr(line, '\n');
                    if (nl) *nl = '\0';
                    if (line[0] && (!tree || !merge_find_path(tree, tc, line))) {
                        merge_delete_worktree_path(repo, line);
                    }
                    line = nl ? nl + 1 : nullptr;
                }
            }
            delete[] data;
        }
        CloseHandle(f);
    }
    delete[] tree;

    // Rebuild index from ORIG tree
    if (!git_index_lock(repo, 5000)) {
        if (error_out) snprintf(error_out, error_size, "Could not lock index");
        return false;
    }
    size_t count = 0;
    GitIndexEntry* t2 = git_read_tree_flat_alloc(repo, orig.tree_sha, &count);
    if (!t2) {
        git_index_unlock(repo);
        if (error_out) snprintf(error_out, error_size, "Could not read ORIG tree");
        return false;
    }
    GitIndexFull index = {};
    index.version = 2;
    index.capacity = count > 0 ? count : 1;
    index.entries = new (std::nothrow) GitIndexEntryFull[index.capacity];
    if (!index.entries) {
        delete[] t2;
        git_index_unlock(repo);
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        GitIndexEntryFull* e = &index.entries[index.entry_count++];
        memset(e, 0, sizeof(*e));
        strcpy_s(e->path, t2[i].path);
        strcpy_s(e->sha, t2[i].sha);
        e->mode = t2[i].mode;
        e->stage = 0;
    }
    delete[] t2;
    bool w = git_index_write(repo, &index);
    git_index_close_full(&index);
    git_index_unlock(repo);
    if (!w) {
        if (error_out) snprintf(error_out, error_size, "Could not rewrite index");
        return false;
    }

    // Ensure HEAD still at ORIG (should be — we never moved HEAD during conflicted merge)
    if (strcmp(repo->head_sha, orig_sha) != 0 && !repo->head_detached) {
        char ref_path[Git::MAX_REF_NAME + 16];
        snprintf(ref_path, sizeof(ref_path), "refs/heads/%s", repo->head_ref);
        git_ref_update(repo, ref_path, orig_sha);
        strcpy_s(repo->head_sha, orig_sha);
    } else if (repo->head_detached && strcmp(repo->head_sha, orig_sha) != 0) {
        git_ref_update(repo, "HEAD", orig_sha);
        strcpy_s(repo->head_sha, orig_sha);
    }

    merge_clear_state_files(repo);
    if (error_out && error_size) error_out[0] = '\0';
    return true;
}
