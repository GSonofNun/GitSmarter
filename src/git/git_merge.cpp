// git_merge.cpp - Merge base and (future) three-way merge engine
//
// PR-1: paint-down-to-common merge bases over all parents.
// Later PRs: tree merge, content merge, apply/abort/continue.

#include "app.h"

// ============================================================================
// Merge-base flags (paint-down-to-common)
// ============================================================================

namespace MergeBaseFlags {
    constexpr uint8_t PARENT1 = 0x01;
    constexpr uint8_t PARENT2 = 0x02;
    constexpr uint8_t STALE   = 0x04;
    constexpr uint8_t RESULT  = 0x08;
}

// Open-addressing map: hex SHA -> flags + committer time
struct MergeBaseNodeMap {
    struct Entry {
        char sha[Git::SHA1_HEX_SIZE + 1];
        uint8_t flags;
        int64_t committer_time;
        bool used;
    };

    Entry* entries = nullptr;
    size_t bucket_count = 0;
    size_t count = 0;

    bool init(size_t expected = 256) {
        bucket_count = 1;
        while (bucket_count < expected * 2) bucket_count <<= 1;
        if (bucket_count < 16) bucket_count = 16;
        entries = new (std::nothrow) Entry[bucket_count];
        if (!entries) {
            bucket_count = 0;
            return false;
        }
        memset(entries, 0, bucket_count * sizeof(Entry));
        count = 0;
        return true;
    }

    void free_map() {
        delete[] entries;
        entries = nullptr;
        bucket_count = 0;
        count = 0;
    }

    static uint32_t hash_sha(const char* sha, size_t buckets) {
        uint32_t h = 0;
        for (int i = 0; i < 8 && sha[i]; i++) {
            h = h * 31 + static_cast<uint8_t>(sha[i]);
        }
        return buckets ? (h & static_cast<uint32_t>(buckets - 1)) : 0;
    }

    Entry* find_slot(const char* sha) const {
        if (!entries || !sha || bucket_count == 0) return nullptr;
        uint32_t idx = hash_sha(sha, bucket_count);
        for (size_t probe = 0; probe < bucket_count; probe++) {
            size_t i = (idx + probe) & (bucket_count - 1);
            if (!entries[i].used) return &entries[i];
            if (strcmp(entries[i].sha, sha) == 0) return &entries[i];
        }
        return nullptr;
    }

    bool grow() {
        size_t old_n = bucket_count;
        Entry* old = entries;
        bucket_count *= 2;
        entries = new (std::nothrow) Entry[bucket_count];
        if (!entries) {
            entries = old;
            bucket_count = old_n;
            return false;
        }
        memset(entries, 0, bucket_count * sizeof(Entry));
        count = 0;
        for (size_t i = 0; i < old_n; i++) {
            if (!old[i].used) continue;
            Entry* slot = find_slot(old[i].sha);
            if (!slot) {
                delete[] entries;
                entries = old;
                bucket_count = old_n;
                return false;
            }
            *slot = old[i];
            count++;
        }
        delete[] old;
        return true;
    }

    // OR flags into the node; returns true if flags changed (caller should re-enqueue).
    bool or_flags(const char* sha, uint8_t add_flags, int64_t committer_time, uint8_t* out_flags) {
        if (!sha || !entries) return false;
        if ((count + 1) * 4 >= bucket_count * 3) {
            if (!grow()) return false;
        }
        Entry* slot = find_slot(sha);
        if (!slot) return false;

        if (!slot->used) {
            strcpy_s(slot->sha, sha);
            slot->flags = add_flags;
            slot->committer_time = committer_time;
            slot->used = true;
            count++;
            if (out_flags) *out_flags = slot->flags;
            return true;
        }

        uint8_t before = slot->flags;
        slot->flags = static_cast<uint8_t>(slot->flags | add_flags);
        // Prefer a known non-zero timestamp if we learn one later
        if (committer_time != 0 && slot->committer_time == 0) {
            slot->committer_time = committer_time;
        }
        if (out_flags) *out_flags = slot->flags;
        return slot->flags != before;
    }

    Entry* get(const char* sha) const {
        if (!entries || !sha) return nullptr;
        uint32_t idx = hash_sha(sha, bucket_count);
        for (size_t probe = 0; probe < bucket_count; probe++) {
            size_t i = (idx + probe) & (bucket_count - 1);
            if (!entries[i].used) return nullptr;
            if (strcmp(entries[i].sha, sha) == 0) return &entries[i];
        }
        return nullptr;
    }
};

// Max-heap priority queue ordered by committer_time (newest first).
// Sequence breaks ties so equal timestamps stay stable under re-inserts.
struct MergeBaseHeap {
    struct Item {
        char sha[Git::SHA1_HEX_SIZE + 1];
        int64_t time;
        uint32_t seq;
    };

    Item* items = nullptr;
    size_t count = 0;
    size_t capacity = 0;
    uint32_t next_seq = 0;

    bool ensure(size_t need) {
        if (need <= capacity) return true;
        size_t new_cap = capacity == 0 ? 64 : capacity * 2;
        while (new_cap < need) new_cap *= 2;
        Item* grown = new (std::nothrow) Item[new_cap];
        if (!grown) return false;
        if (items) {
            memcpy(grown, items, count * sizeof(Item));
            delete[] items;
        }
        items = grown;
        capacity = new_cap;
        return true;
    }

    void free_heap() {
        delete[] items;
        items = nullptr;
        count = 0;
        capacity = 0;
    }

    static bool better(const Item& a, const Item& b) {
        if (a.time != b.time) return a.time > b.time;
        return a.seq < b.seq;  // earlier enqueue wins on tie
    }

    bool push(const char* sha, int64_t time) {
        if (!ensure(count + 1)) return false;
        size_t i = count++;
        strcpy_s(items[i].sha, sha);
        items[i].time = time;
        items[i].seq = next_seq++;
        while (i > 0) {
            size_t parent = (i - 1) / 2;
            if (!better(items[i], items[parent])) break;
            Item tmp = items[i];
            items[i] = items[parent];
            items[parent] = tmp;
            i = parent;
        }
        return true;
    }

    bool pop(Item* out) {
        if (count == 0 || !out) return false;
        *out = items[0];
        items[0] = items[--count];
        size_t i = 0;
        for (;;) {
            size_t left = i * 2 + 1;
            size_t right = left + 1;
            if (left >= count) break;
            size_t best = left;
            if (right < count && better(items[right], items[left])) best = right;
            if (!better(items[best], items[i])) break;
            Item tmp = items[i];
            items[i] = items[best];
            items[best] = tmp;
            i = best;
        }
        return true;
    }

    bool empty() const { return count == 0; }
};

static int merge_base_sha_cmp(const void* a, const void* b) {
    return strcmp(static_cast<const char*>(a), static_cast<const char*>(b));
}

static bool merge_base_load_and_seed(GitRepository* repo, const char* sha, uint8_t side_flag,
                                     MergeBaseNodeMap* map, MergeBaseHeap* heap) {
    GitCommitWalkInfo info = {};
    if (!git_commit_walk_info(repo, sha, &info)) {
        return false;
    }

    uint8_t flags = 0;
    bool changed = map->or_flags(sha, side_flag, info.committer_time, &flags);
    git_commit_walk_info_free(&info);

    if (changed) {
        MergeBaseNodeMap::Entry* e = map->get(sha);
        if (e && !heap->push(sha, e->committer_time)) return false;
    }
    return true;
}

void git_merge_base_set_free(MergeBaseSet* set) {
    if (!set) return;
    delete[] set->shas;
    set->shas = nullptr;
    set->count = 0;
}

// Paint-down-to-common: timestamp-ordered walk, all parents, multi-base set.
// RESULT marks best common ancestors; STALE propagates to ancestry only so
// the candidate itself remains a result (not silently dropped).
bool git_merge_bases(GitRepository* repo,
                     const char* commit_a, const char* commit_b,
                     MergeBaseSet* out) {
    if (!repo || !repo->is_valid || !commit_a || !commit_b || !out) return false;
    if (commit_a[0] == '\0' || commit_b[0] == '\0') return false;

    memset(out, 0, sizeof(MergeBaseSet));

    // Same commit: the only base is itself
    if (strcmp(commit_a, commit_b) == 0) {
        out->shas = new (std::nothrow) char[1][Git::SHA1_HEX_SIZE + 1];
        if (!out->shas) return false;
        strcpy_s(out->shas[0], commit_a);
        out->count = 1;
        return true;
    }

    MergeBaseNodeMap map;
    MergeBaseHeap heap;
    if (!map.init(512)) return false;

    if (!merge_base_load_and_seed(repo, commit_a, MergeBaseFlags::PARENT1, &map, &heap) ||
        !merge_base_load_and_seed(repo, commit_b, MergeBaseFlags::PARENT2, &map, &heap)) {
        map.free_map();
        heap.free_heap();
        return false;
    }

    while (!heap.empty()) {
        MergeBaseHeap::Item item;
        if (!heap.pop(&item)) break;

        MergeBaseNodeMap::Entry* node = map.get(item.sha);
        if (!node) continue;

        // Stale snapshot: node may have been updated after this heap entry was pushed
        if (item.time < node->committer_time) continue;

        uint8_t flags = node->flags;

        // Fully stale and already fully painted — skip parent expansion only if
        // both sides already known and STALE (nothing new to learn).
        // Still expand parents when STALE to paint ancestry, but only once per flag change.

        bool both = (flags & MergeBaseFlags::PARENT1) && (flags & MergeBaseFlags::PARENT2);
        if (both && !(flags & MergeBaseFlags::RESULT)) {
            // Mark as a result; STALE goes to ancestry only (not clearing RESULT).
            map.or_flags(item.sha, MergeBaseFlags::RESULT, node->committer_time, &flags);
        }

        // Load parents and propagate flags
        GitCommitWalkInfo info = {};
        if (!git_commit_walk_info(repo, item.sha, &info)) {
            // Missing object: treat as leaf (no parents)
            continue;
        }

        // Ensure our node's committer time is accurate
        if (info.committer_time != 0 && node->committer_time == 0) {
            node->committer_time = info.committer_time;
        }

        uint8_t propagate = flags & (MergeBaseFlags::PARENT1 | MergeBaseFlags::PARENT2);
        if (both) {
            // Paint ancestry stale so worse common ancestors are not reported
            propagate = static_cast<uint8_t>(propagate | MergeBaseFlags::STALE);
        }

        for (size_t p = 0; p < info.parent_count; p++) {
            const char* psha = info.parents[p];
            if (!psha || psha[0] == '\0') continue;

            // Parent may not be loaded yet — fetch time on first touch
            int64_t ptime = 0;
            MergeBaseNodeMap::Entry* existing = map.get(psha);
            if (existing) {
                ptime = existing->committer_time;
            } else {
                GitCommitWalkInfo pinfo = {};
                if (git_commit_walk_info(repo, psha, &pinfo)) {
                    ptime = pinfo.committer_time;
                    git_commit_walk_info_free(&pinfo);
                }
            }

            uint8_t new_flags = 0;
            bool changed = map.or_flags(psha, propagate, ptime, &new_flags);
            if (changed) {
                MergeBaseNodeMap::Entry* pe = map.get(psha);
                int64_t push_time = pe ? pe->committer_time : ptime;
                if (!heap.push(psha, push_time)) {
                    git_commit_walk_info_free(&info);
                    map.free_map();
                    heap.free_heap();
                    return false;
                }
            }
        }

        git_commit_walk_info_free(&info);
    }

    // Collect RESULT nodes that are not STALE
    size_t result_count = 0;
    for (size_t i = 0; i < map.bucket_count; i++) {
        if (!map.entries[i].used) continue;
        uint8_t f = map.entries[i].flags;
        if ((f & MergeBaseFlags::RESULT) && !(f & MergeBaseFlags::STALE)) {
            result_count++;
        }
    }

    if (result_count > 0) {
        out->shas = new (std::nothrow) char[result_count][Git::SHA1_HEX_SIZE + 1];
        if (!out->shas) {
            map.free_map();
            heap.free_heap();
            return false;
        }
        size_t n = 0;
        for (size_t i = 0; i < map.bucket_count; i++) {
            if (!map.entries[i].used) continue;
            uint8_t f = map.entries[i].flags;
            if ((f & MergeBaseFlags::RESULT) && !(f & MergeBaseFlags::STALE)) {
                strcpy_s(out->shas[n], map.entries[i].sha);
                n++;
            }
        }
        out->count = n;

        // Deterministic order for tests: lexicographic by SHA
        if (out->count > 1) {
            qsort(out->shas, out->count, sizeof(out->shas[0]), merge_base_sha_cmp);
        }
    }

    map.free_map();
    heap.free_heap();
    return true;
}

bool git_merge_base_single(GitRepository* repo,
                           const char* commit_a, const char* commit_b,
                           char* out_base_sha, size_t out_size) {
    if (!out_base_sha || out_size < Git::SHA1_HEX_SIZE + 1) return false;
    out_base_sha[0] = '\0';

    MergeBaseSet set = {};
    if (!git_merge_bases(repo, commit_a, commit_b, &set)) {
        return false;
    }

    bool ok = (set.count == 1);
    if (ok) {
        strcpy_s(out_base_sha, out_size, set.shas[0]);
    }
    git_merge_base_set_free(&set);
    return ok;
}
