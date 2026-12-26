#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "buffer.h"
#include "clock.h"
#include "hashtable.h"
#include "heap.h"
#include "list.h"
#include "net.h"
#include "protocol.h"
#include "thread_pool.h"
#include "zset.h"

using namespace nanoredis;

namespace {

// ---- Keyspace ----------------------------------------------------------------

enum class ValueType : uint8_t { String, ZSet };

// A key and its value in the keyspace.
struct Entry : HNode, HeapSlot {  // HeapSlot tracks the key's TTL in g_data.heap
    explicit Entry(ValueType t) : type(t) {}
    ~Entry() {
        if (type == ValueType::ZSet) {
            zset_clear(&zset);
        }
    }
    Entry(const Entry &) = delete;
    Entry &operator=(const Entry &) = delete;

    std::string key;
    ValueType type;
    std::string str;  // ValueType::String
    ZSet zset;        // ValueType::ZSet
};

// Lookup key: carries only the hash and the key bytes.
struct LookupKey : HNode {
    std::string key;
};

struct Conn;

struct {
    HMap db;  // the top-level keyspace
    std::vector<std::unique_ptr<Conn>> fd2conn;  // connections indexed by fd
    DList idle_list;  // connections ordered by last activity, oldest first
    uint64_t idle_timeout_ms = 5000;
    std::vector<HeapItem> heap;  // key expiration deadlines (monotonic ms)
} g_data;

// Sets or clears (ttl_ms < 0) the time-to-live of a key.
void entry_set_ttl(Entry *entry, int64_t ttl_ms) {
    if (ttl_ms < 0 && entry->heap_idx != kNotInHeap) {
        heap_delete(g_data.heap, entry->heap_idx);
    } else if (ttl_ms >= 0) {
        uint64_t expire_at = monotonic_ms() + static_cast<uint64_t>(ttl_ms);
        heap_upsert(g_data.heap, entry, expire_at);
    }
}

// Sorted sets larger than this are freed on a worker thread.
constexpr size_t kLargeContainerSize = 1000;

ThreadPool &background_pool() {
    static ThreadPool pool(4);
    return pool;
}

void entry_destroy(Entry *entry) {
    entry_set_ttl(entry, -1);
    if (entry->type == ValueType::ZSet && zset_size(&entry->zset) > kLargeContainerSize) {
        // Hand the members to a worker; the event loop only frees the empty shell.
        auto *detached = new ZSet(entry->zset);
        entry->zset = ZSet{};
        background_pool().enqueue([detached] {
            zset_clear(detached);
            delete detached;
        });
    }
    delete entry;
}

bool entry_eq(const HNode *node, const HNode *key) {
    return static_cast<const Entry *>(node)->key == static_cast<const LookupKey *>(key)->key;
}

LookupKey make_key(const std::string &key) {
    LookupKey k;
    k.key = key;
    k.hcode = str_hash(reinterpret_cast<const uint8_t *>(key.data()), key.size());
    return k;
}

Entry *lookup_entry(const std::string &name) {
    LookupKey key = make_key(name);
    return static_cast<Entry *>(hm_lookup(&g_data.db, &key, entry_eq));
}

Entry *insert_entry(const std::string &name, ValueType type) {
    auto *entry = new Entry(type);
    entry->key = name;
    entry->hcode = make_key(name).hcode;
    hm_insert(&g_data.db, entry);
    return entry;
}

bool parse_double(const std::string &s, double &out) {
    char *end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return !s.empty() && end == s.c_str() + s.size() && !std::isnan(out);
}

bool parse_int(const std::string &s, int64_t &out) {
    char *end = nullptr;
    out = std::strtoll(s.c_str(), &end, 10);
    return !s.empty() && end == s.c_str() + s.size();
}

// ---- Commands ------------------------------------------------------------------

using Args = std::vector<std::string>;

void do_get(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        return out_nil(out);
    }
    if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "not a string value");
    }
    out_str(out, entry->str);
}

void do_set(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        entry = insert_entry(cmd[1], ValueType::String);
    } else if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "a non-string value exists");
    }
    entry->str = cmd[2];
    out_nil(out);
}

void do_del(const Args &cmd, Buffer &out) {
    LookupKey key = make_key(cmd[1]);
    HNode *node = hm_delete(&g_data.db, &key, entry_eq);
    if (node != nullptr) {
        entry_destroy(static_cast<Entry *>(node));
    }
    out_int(out, node != nullptr ? 1 : 0);
}

// pexpire key milliseconds  (a negative value removes the TTL)
void do_pexpire(const Args &cmd, Buffer &out) {
    int64_t ttl_ms = 0;
    if (!parse_int(cmd[2], ttl_ms)) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    Entry *entry = lookup_entry(cmd[1]);
    if (entry != nullptr) {
        entry_set_ttl(entry, ttl_ms);
    }
    out_int(out, entry != nullptr ? 1 : 0);
}

// expire key seconds  (a negative value removes the TTL)
void do_expire(const Args &cmd, Buffer &out) {
    int64_t ttl_s = 0;
    if (!parse_int(cmd[2], ttl_s)) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    if (ttl_s > INT64_MAX / 1000) {
        return out_err(out, ERR_BAD_ARG, "expire time is too large");
    }
    Entry *entry = lookup_entry(cmd[1]);
    if (entry != nullptr) {
        entry_set_ttl(entry, ttl_s < 0 ? -1 : ttl_s * 1000);
    }
    out_int(out, entry != nullptr ? 1 : 0);
}

// Shared by setex/psetex: sets the string value and a TTL of `ttl * unit_ms` milliseconds.
void set_with_ttl(const Args &cmd, Buffer &out, int64_t unit_ms) {
    int64_t ttl = 0;
    if (!parse_int(cmd[2], ttl)) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    if (ttl <= 0 || ttl > INT64_MAX / unit_ms) {
        return out_err(out, ERR_BAD_ARG, "invalid expire time");
    }
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        entry = insert_entry(cmd[1], ValueType::String);
    } else if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "a non-string value exists");
    }
    entry->str = cmd[3];
    entry_set_ttl(entry, ttl * unit_ms);
    out_nil(out);
}

// setex key seconds value  ->  nil; sets the string value and a TTL in one step
void do_setex(const Args &cmd, Buffer &out) { set_with_ttl(cmd, out, 1000); }

// psetex key ms value  ->  nil; like setex with a TTL in milliseconds
void do_psetex(const Args &cmd, Buffer &out) { set_with_ttl(cmd, out, 1); }

// persist key  ->  1 if a TTL was removed, 0 if the key is missing or has no TTL
void do_persist(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr || entry->heap_idx == kNotInHeap) {
        return out_int(out, 0);
    }
    entry_set_ttl(entry, -1);
    out_int(out, 1);
}

// pttl key  ->  remaining ms, -1 if the key has no TTL, -2 if it does not exist
void do_pttl(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        return out_int(out, -2);
    }
    if (entry->heap_idx == kNotInHeap) {
        return out_int(out, -1);
    }
    uint64_t expire_at = g_data.heap[entry->heap_idx].val;
    uint64_t now = monotonic_ms();
    out_int(out, expire_at > now ? static_cast<int64_t>(expire_at - now) : 0);
}

// ttl key  ->  remaining seconds (rounded to nearest), -1 if no TTL, -2 if no key
void do_ttl(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        return out_int(out, -2);
    }
    if (entry->heap_idx == kNotInHeap) {
        return out_int(out, -1);
    }
    uint64_t expire_at = g_data.heap[entry->heap_idx].val;
    uint64_t now = monotonic_ms();
    uint64_t remaining_ms = expire_at > now ? expire_at - now : 0;
    out_int(out, static_cast<int64_t>((remaining_ms + 500) / 1000));
}

// Absolute expiry of ``key`` as a Unix timestamp in ms, -1 if it has no TTL, -2 if it is missing.
int64_t expire_time_ms(const std::string &key) {
    Entry *entry = lookup_entry(key);
    if (entry == nullptr) {
        return -2;
    }
    if (entry->heap_idx == kNotInHeap) {
        return -1;
    }
    uint64_t expire_at = g_data.heap[entry->heap_idx].val;
    uint64_t now = monotonic_ms();
    uint64_t remaining_ms = expire_at > now ? expire_at - now : 0;
    uint64_t wall_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    return static_cast<int64_t>(wall_ms + remaining_ms);
}

// pexpiretime key  ->  Unix timestamp (ms) at which the key expires, -1 if no TTL, -2 if no key
void do_pexpiretime(const Args &cmd, Buffer &out) {
    out_int(out, expire_time_ms(cmd[1]));
}

// expiretime key  ->  Unix timestamp (seconds, rounded down) at which the key expires, -1 / -2 as above
void do_expiretime(const Args &cmd, Buffer &out) {
    int64_t ms = expire_time_ms(cmd[1]);
    out_int(out, ms < 0 ? ms : ms / 1000);
}

// exists key  ->  1 if the key exists (of any type), 0 otherwise
void do_exists(const Args &cmd, Buffer &out) {
    out_int(out, lookup_entry(cmd[1]) != nullptr ? 1 : 0);
}

// type key  ->  "string", "zset", or "none" if the key does not exist
void do_type(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        return out_str(out, std::string("none"));
    }
    out_str(out, std::string(entry->type == ValueType::String ? "string" : "zset"));
}

// Moves the entry stored under `from` to `to`, replacing any existing `to`. `from` must exist.
void move_key(const std::string &from, const std::string &to) {
    if (from == to) {
        return;
    }
    LookupKey src = make_key(from);
    LookupKey dst = make_key(to);
    HNode *old = hm_delete(&g_data.db, &dst, entry_eq);
    if (old != nullptr) {
        entry_destroy(static_cast<Entry *>(old));
    }
    Entry *entry = static_cast<Entry *>(hm_delete(&g_data.db, &src, entry_eq));
    entry->key = to;
    entry->hcode = dst.hcode;
    hm_insert(&g_data.db, entry);
}

// rename key newkey  ->  nil; moves the value (and its TTL) to newkey, replacing any existing key
void do_rename(const Args &cmd, Buffer &out) {
    if (lookup_entry(cmd[1]) == nullptr) {
        return out_err(out, ERR_BAD_ARG, "no such key");
    }
    move_key(cmd[1], cmd[2]);
    out_nil(out);
}

// renamenx key newkey  ->  1 if renamed, 0 if newkey already exists (or equals key); errors if key is missing
void do_renamenx(const Args &cmd, Buffer &out) {
    if (lookup_entry(cmd[1]) == nullptr) {
        return out_err(out, ERR_BAD_ARG, "no such key");
    }
    if (cmd[1] == cmd[2] || lookup_entry(cmd[2]) != nullptr) {
        return out_int(out, 0);
    }
    move_key(cmd[1], cmd[2]);
    out_int(out, 1);
}

// dbsize  ->  number of keys
void do_dbsize(const Args &, Buffer &out) {
    out_int(out, static_cast<int64_t>(hm_size(&g_data.db)));
}

// strlen key  ->  length in bytes of the string value, 0 if the key does not exist
void do_strlen(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        return out_int(out, 0);
    }
    if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "not a string value");
    }
    out_int(out, static_cast<int64_t>(entry->str.size()));
}

// append key value  ->  length of the string after the append (creates the key if missing)
void do_append(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        entry = insert_entry(cmd[1], ValueType::String);
    } else if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "a non-string value exists");
    }
    entry->str += cmd[2];
    out_int(out, static_cast<int64_t>(entry->str.size()));
}

// setnx key value  ->  1 if the key was set, 0 if it already existed (of any type)
void do_setnx(const Args &cmd, Buffer &out) {
    if (lookup_entry(cmd[1]) != nullptr) {
        return out_int(out, 0);
    }
    insert_entry(cmd[1], ValueType::String)->str = cmd[2];
    out_int(out, 1);
}

// getdel key  ->  the string value (the key is removed), or nil if missing
void do_getdel(const Args &cmd, Buffer &out) {
    LookupKey key = make_key(cmd[1]);
    HNode *node = hm_lookup(&g_data.db, &key, entry_eq);
    if (node == nullptr) {
        return out_nil(out);
    }
    Entry *entry = static_cast<Entry *>(node);
    if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "not a string value");
    }
    out_str(out, entry->str);
    hm_delete(&g_data.db, &key, entry_eq);
    entry_destroy(entry);
}

// getset key value  ->  the previous string value (or nil if missing); the key now holds value
void do_getset(const Args &cmd, Buffer &out) {
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        insert_entry(cmd[1], ValueType::String)->str = cmd[2];
        return out_nil(out);
    }
    if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "not a string value");
    }
    out_str(out, entry->str);
    entry->str = cmd[2];
}

// getrange key start end  ->  substring between the inclusive byte offsets; negative offsets
// count from the end of the string, out-of-range offsets are clamped, "" if the key is missing
void do_getrange(const Args &cmd, Buffer &out) {
    int64_t start = 0;
    int64_t end = 0;
    if (!parse_int(cmd[2], start) || !parse_int(cmd[3], end)) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    Entry *entry = lookup_entry(cmd[1]);
    if (entry == nullptr) {
        return out_str(out, std::string());
    }
    if (entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "not a string value");
    }
    const int64_t len = static_cast<int64_t>(entry->str.size());
    if (start < 0) {
        start = start + len < 0 ? 0 : start + len;
    }
    if (end < 0) {
        end += len;
    }
    if (end >= len) {
        end = len - 1;
    }
    if (len == 0 || start > end || end < 0) {
        return out_str(out, std::string());
    }
    out_str(out, entry->str.substr(static_cast<size_t>(start), static_cast<size_t>(end - start + 1)));
}

// setrange key offset value  ->  length of the string after overwriting it from byte ``offset``
// (zero-padded if the string is shorter than ``offset``); errors on a negative offset or a result
// above 512 MiB. An empty value leaves the key untouched, and a missing key stays missing.
void do_setrange(const Args &cmd, Buffer &out) {
    constexpr int64_t kMaxStringLen = 512 * 1024 * 1024;
    int64_t offset = 0;
    if (!parse_int(cmd[2], offset) || offset < 0) {
        return out_err(out, ERR_BAD_ARG, "offset is out of range");
    }
    const std::string &value = cmd[3];
    Entry *entry = lookup_entry(cmd[1]);
    if (entry != nullptr && entry->type != ValueType::String) {
        return out_err(out, ERR_BAD_TYP, "not a string value");
    }
    if (value.empty()) {
        return out_int(out, entry == nullptr ? 0 : static_cast<int64_t>(entry->str.size()));
    }
    if (offset > kMaxStringLen || static_cast<int64_t>(value.size()) > kMaxStringLen - offset) {
        return out_err(out, ERR_BAD_ARG, "string exceeds maximum allowed size");
    }
    if (entry == nullptr) {
        entry = insert_entry(cmd[1], ValueType::String);
    }
    const size_t end = static_cast<size_t>(offset) + value.size();
    if (entry->str.size() < end) {
        entry->str.resize(end, '\0');
    }
    entry->str.replace(static_cast<size_t>(offset), value.size(), value);
    out_int(out, static_cast<int64_t>(entry->str.size()));
}

// Adds ``delta`` to the integer stored as a string at ``key`` (a missing key counts as 0).
void incr_by(const std::string &key, int64_t delta, Buffer &out) {
    Entry *entry = lookup_entry(key);
    int64_t value = 0;
    if (entry != nullptr) {
        if (entry->type != ValueType::String) {
            return out_err(out, ERR_BAD_TYP, "a non-string value exists");
        }
        errno = 0;
        if (!parse_int(entry->str, value) || errno == ERANGE) {
            return out_err(out, ERR_BAD_ARG, "value is not an integer");
        }
    }
    if ((delta > 0 && value > INT64_MAX - delta) || (delta < 0 && value < INT64_MIN - delta)) {
        return out_err(out, ERR_BAD_ARG, "increment would overflow");
    }
    value += delta;
    if (entry == nullptr) {
        entry = insert_entry(key, ValueType::String);
    }
    entry->str = std::to_string(value);
    out_int(out, value);
}

// incr key / decr key  ->  new value
void do_incr(const Args &cmd, Buffer &out) { incr_by(cmd[1], 1, out); }
void do_decr(const Args &cmd, Buffer &out) { incr_by(cmd[1], -1, out); }

// incrby key delta  ->  new value
void do_incrby(const Args &cmd, Buffer &out) {
    int64_t delta = 0;
    errno = 0;
    if (!parse_int(cmd[2], delta) || errno == ERANGE) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    incr_by(cmd[1], delta, out);
}

// decrby key delta  ->  new value after subtracting ``delta``
void do_decrby(const Args &cmd, Buffer &out) {
    int64_t delta = 0;
    errno = 0;
    if (!parse_int(cmd[2], delta) || errno == ERANGE) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    if (delta == INT64_MIN) {  // -delta is not representable
        return out_err(out, ERR_BAD_ARG, "decrement would overflow");
    }
    incr_by(cmd[1], -delta, out);
}

// Formats a double with the fewest significant digits that parse back to the same value.
std::string format_double(double value) {
    char buf[40];
    for (int precision = 1; precision <= 17; precision++) {
        std::snprintf(buf, sizeof(buf), "%.*g", precision, value);
        if (std::strtod(buf, nullptr) == value) {
            break;
        }
    }
    return buf;
}

// incrbyfloat key delta  ->  the new value as a string (a missing key counts as 0)
void do_incrbyfloat(const Args &cmd, Buffer &out) {
    double delta = 0;
    if (!parse_double(cmd[2], delta) || !std::isfinite(delta)) {
        return out_err(out, ERR_BAD_ARG, "expected a finite float");
    }
    Entry *entry = lookup_entry(cmd[1]);
    double value = 0;
    if (entry != nullptr) {
        if (entry->type != ValueType::String) {
            return out_err(out, ERR_BAD_TYP, "a non-string value exists");
        }
        if (!parse_double(entry->str, value) || !std::isfinite(value)) {
            return out_err(out, ERR_BAD_ARG, "value is not a float");
        }
    }
    value += delta;
    if (!std::isfinite(value)) {
        return out_err(out, ERR_BAD_ARG, "increment would overflow");
    }
    if (entry == nullptr) {
        entry = insert_entry(cmd[1], ValueType::String);
    }
    entry->str = format_double(value);
    out_str(out, entry->str);
}

void do_keys(const Args &, Buffer &out) {
    out_arr(out, static_cast<uint32_t>(hm_size(&g_data.db)));
    hm_foreach(
        &g_data.db,
        [](HNode *node, void *arg) {
            out_str(*static_cast<Buffer *>(arg), static_cast<Entry *>(node)->key);
            return true;
        },
        &out);
}

// Returns the sorted set stored at `name`. A missing key yields an empty set
// when `create` is false. Emits an error and returns null on a type mismatch.
ZSet *expect_zset(const std::string &name, bool create, Buffer &out) {
    static ZSet empty;
    Entry *entry = lookup_entry(name);
    if (entry == nullptr) {
        return create ? &insert_entry(name, ValueType::ZSet)->zset : &empty;
    }
    if (entry->type != ValueType::ZSet) {
        out_err(out, ERR_BAD_TYP, "expected a sorted set");
        return nullptr;
    }
    return &entry->zset;
}

// zadd key score name
void do_zadd(const Args &cmd, Buffer &out) {
    double score = 0;
    if (!parse_double(cmd[2], score)) {
        return out_err(out, ERR_BAD_ARG, "expected a float score");
    }
    ZSet *zset = expect_zset(cmd[1], true, out);
    if (zset == nullptr) {
        return;
    }
    bool added = zset_insert(zset, cmd[3].data(), cmd[3].size(), score);
    out_int(out, added ? 1 : 0);
}

// zincrby key delta name  ->  the new score (the member is created with `delta` if missing)
void do_zincrby(const Args &cmd, Buffer &out) {
    double delta = 0;
    if (!parse_double(cmd[2], delta)) {
        return out_err(out, ERR_BAD_ARG, "expected a float increment");
    }
    ZSet *zset = expect_zset(cmd[1], true, out);
    if (zset == nullptr) {
        return;
    }
    ZNode *node = zset_lookup(zset, cmd[3].data(), cmd[3].size());
    double score = node != nullptr ? node->score + delta : delta;
    if (std::isnan(score)) {  // e.g. +inf + -inf
        return out_err(out, ERR_BAD_ARG, "resulting score is not a number");
    }
    zset_insert(zset, cmd[3].data(), cmd[3].size(), score);
    out_dbl(out, score);
}

// Number of members ordered before the first one with score >= `score`.
int64_t zset_count_below(ZSet *zset, double score) {
    ZNode *node = zset_seekge(zset, score, "", 0);
    return node != nullptr ? znode_rank(node) : static_cast<int64_t>(zset_size(zset));
}

// zcount key min max  ->  number of members with min <= score <= max
void do_zcount(const Args &cmd, Buffer &out) {
    double lo = 0;
    double hi = 0;
    if (!parse_double(cmd[2], lo) || !parse_double(cmd[3], hi)) {
        return out_err(out, ERR_BAD_ARG, "expected float score bounds");
    }
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    if (lo > hi) {
        return out_int(out, 0);
    }
    // Members with score <= hi are those before the first score >= nextafter(hi).
    int64_t end = std::isinf(hi) && hi > 0
                      ? static_cast<int64_t>(zset_size(zset))
                      : zset_count_below(zset, std::nextafter(hi, INFINITY));
    out_int(out, end - zset_count_below(zset, lo));
}

// zremrangebyscore key min max  ->  number of members removed with min <= score <= max
void do_zremrangebyscore(const Args &cmd, Buffer &out) {
    double lo = 0;
    double hi = 0;
    if (!parse_double(cmd[2], lo) || !parse_double(cmd[3], hi)) {
        return out_err(out, ERR_BAD_ARG, "expected float score bounds");
    }
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    int64_t removed = 0;
    ZNode *node = lo > hi ? nullptr : zset_seekge(zset, lo, "", 0);
    while (node != nullptr && node->score <= hi) {
        ZNode *next = znode_offset(node, 1);  // fetch before the node is unlinked and freed
        zset_delete(zset, node);
        node = next;
        ++removed;
    }
    out_int(out, removed);
}

// zremrangebyrank key start stop  ->  number of members removed with start <= rank <= stop
// (zero-based, ascending; negative ranks count from the highest member, out-of-range ranks are clamped)
void do_zremrangebyrank(const Args &cmd, Buffer &out) {
    int64_t start = 0;
    int64_t stop = 0;
    if (!parse_int(cmd[2], start) || !parse_int(cmd[3], stop)) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    const int64_t size = static_cast<int64_t>(zset_size(zset));
    if (start < 0) {
        start = start + size < 0 ? 0 : start + size;
    }
    if (stop < 0) {
        stop += size;
    }
    if (stop >= size) {
        stop = size - 1;
    }
    if (start > stop) {
        return out_int(out, 0);
    }
    ZNode *node = znode_offset(zset_seekge(zset, -std::numeric_limits<double>::infinity(), "", 0), start);
    int64_t removed = 0;
    while (node != nullptr && removed <= stop - start) {
        ZNode *next = znode_offset(node, 1);  // fetch before the node is unlinked and freed
        zset_delete(zset, node);
        node = next;
        ++removed;
    }
    out_int(out, removed);
}

// zrem key name
void do_zrem(const Args &cmd, Buffer &out) {
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    ZNode *node = zset_lookup(zset, cmd[2].data(), cmd[2].size());
    if (node != nullptr) {
        zset_delete(zset, node);
    }
    out_int(out, node != nullptr ? 1 : 0);
}

// zscore key name
void do_zscore(const Args &cmd, Buffer &out) {
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    ZNode *node = zset_lookup(zset, cmd[2].data(), cmd[2].size());
    if (node == nullptr) {
        return out_nil(out);
    }
    out_dbl(out, node->score);
}

// zrank key name
void do_zrank(const Args &cmd, Buffer &out) {
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    ZNode *node = zset_lookup(zset, cmd[2].data(), cmd[2].size());
    if (node == nullptr) {
        return out_nil(out);
    }
    out_int(out, znode_rank(node));
}

// zrevrank key name  ->  zero-based rank counting from the highest score, or nil
void do_zrevrank(const Args &cmd, Buffer &out) {
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    ZNode *node = zset_lookup(zset, cmd[2].data(), cmd[2].size());
    if (node == nullptr) {
        return out_nil(out);
    }
    out_int(out, static_cast<int64_t>(zset_size(zset)) - 1 - znode_rank(node));
}

// Removes the lowest (or highest) scored member and returns it as [name, score];
// an empty array if the set is empty or missing.
void zpop(const Args &cmd, Buffer &out, bool highest) {
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    size_t size = zset_size(zset);
    if (size == 0) {
        return out_arr(out, 0);
    }
    ZNode *node = zset_seekge(zset, -INFINITY, "", 0);
    if (highest) {
        node = znode_offset(node, static_cast<int64_t>(size) - 1);
    }
    size_t ctx = out_begin_arr(out);
    out_str(out, node->name);
    out_dbl(out, node->score);
    out_end_arr(out, ctx, 2);
    zset_delete(zset, node);
}

// zpopmin key  ->  [name, score] of the lowest member, removing it
void do_zpopmin(const Args &cmd, Buffer &out) { zpop(cmd, out, false); }

// zpopmax key  ->  [name, score] of the highest member, removing it
void do_zpopmax(const Args &cmd, Buffer &out) { zpop(cmd, out, true); }

// zcard key
void do_zcard(const Args &cmd, Buffer &out) {
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    out_int(out, static_cast<int64_t>(zset_size(zset)));
}

// zquery key score name offset limit
// Seeks to the first member >= (score, name), skips `offset` members, then
// returns up to `limit` (name, score) pairs as a flat array.
void do_zquery(const Args &cmd, Buffer &out) {
    double score = 0;
    if (!parse_double(cmd[2], score)) {
        return out_err(out, ERR_BAD_ARG, "expected a float score");
    }
    int64_t offset = 0;
    int64_t limit = 0;
    if (!parse_int(cmd[4], offset) || !parse_int(cmd[5], limit)) {
        return out_err(out, ERR_BAD_ARG, "expected an integer");
    }
    ZSet *zset = expect_zset(cmd[1], false, out);
    if (zset == nullptr) {
        return;
    }
    if (limit <= 0) {
        return out_arr(out, 0);
    }

    ZNode *node = zset_seekge(zset, score, cmd[3].data(), cmd[3].size());
    node = znode_offset(node, offset);

    size_t ctx = out_begin_arr(out);
    int64_t n = 0;
    while (node != nullptr && n < limit * 2) {
        out_str(out, node->name);
        out_dbl(out, node->score);
        node = znode_offset(node, 1);
        n += 2;
    }
    out_end_arr(out, ctx, static_cast<uint32_t>(n));
}

struct Command {
    const char *name;
    size_t arity;  // number of strings including the command name
    void (*handler)(const Args &, Buffer &);
};

constexpr Command kCommands[] = {
    {"get", 2, do_get},       {"set", 3, do_set},       {"del", 2, do_del},
    {"keys", 1, do_keys},     {"zadd", 4, do_zadd},     {"zrem", 3, do_zrem},
    {"zscore", 3, do_zscore}, {"zrank", 3, do_zrank},   {"zrevrank", 3, do_zrevrank},
    {"zcard", 2, do_zcard},   {"zpopmin", 2, do_zpopmin}, {"zpopmax", 2, do_zpopmax},   {"zincrby", 4, do_zincrby}, {"zcount", 4, do_zcount},
    {"zremrangebyscore", 4, do_zremrangebyscore}, {"zremrangebyrank", 4, do_zremrangebyrank},
    {"zquery", 6, do_zquery}, {"pexpire", 3, do_pexpire}, {"pttl", 2, do_pttl},
    {"pexpiretime", 2, do_pexpiretime}, {"expiretime", 2, do_expiretime},
    {"exists", 2, do_exists}, {"dbsize", 1, do_dbsize},
    {"strlen", 2, do_strlen}, {"append", 3, do_append},
    {"incr", 2, do_incr},     {"decr", 2, do_decr},     {"incrby", 3, do_incrby},
    {"decrby", 3, do_decrby}, {"incrbyfloat", 3, do_incrbyfloat}, {"setnx", 3, do_setnx}, {"getdel", 2, do_getdel},
    {"getset", 3, do_getset}, {"getrange", 4, do_getrange}, {"setrange", 4, do_setrange},
    {"expire", 3, do_expire}, {"ttl", 2, do_ttl},
    {"setex", 4, do_setex}, {"psetex", 4, do_psetex}, {"persist", 2, do_persist}, {"type", 2, do_type},
    {"rename", 3, do_rename}, {"renamenx", 3, do_renamenx},
};

void do_request(const Args &cmd, Buffer &out) {
    for (const Command &c : kCommands) {
        if (cmd.size() == c.arity && cmd[0] == c.name) {
            return c.handler(cmd, out);
        }
    }
    out_err(out, ERR_UNKNOWN, "unknown command");
}

// ---- Connections -----------------------------------------------------------------

struct Conn : DList {  // DList links the connection into g_data.idle_list
    int fd = -1;
    uint64_t last_active_ms = 0;
    // What the event loop should wait for on this socket.
    bool want_read = false;
    bool want_write = false;
    bool want_close = false;
    Buffer incoming;  // bytes received but not yet parsed
    Buffer outgoing;  // responses not yet written
};

void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        die("fcntl()");
    }
}

std::unique_ptr<Conn> handle_accept(int listen_fd) {
    sockaddr_in client_addr = {};
    socklen_t addrlen = sizeof(client_addr);
    int connfd = accept(listen_fd, reinterpret_cast<sockaddr *>(&client_addr), &addrlen);
    if (connfd < 0) {
        return nullptr;
    }
    set_nonblocking(connfd);

    auto conn = std::make_unique<Conn>();
    conn->fd = connfd;
    conn->want_read = true;
    conn->last_active_ms = monotonic_ms();
    dlist_insert_before(&g_data.idle_list, conn.get());
    return conn;
}

void conn_destroy(Conn *conn) {
    close(conn->fd);
    dlist_detach(conn);
    g_data.fd2conn[static_cast<size_t>(conn->fd)].reset();
}

// Moves a connection to the back of the idle list after any activity.
void conn_touch(Conn &conn) {
    conn.last_active_ms = monotonic_ms();
    dlist_detach(&conn);
    dlist_insert_before(&g_data.idle_list, &conn);
}

// Milliseconds until the next timer (idle connection or key TTL), or -1.
int next_timer_ms() {
    uint64_t next = UINT64_MAX;
    if (!dlist_empty(&g_data.idle_list)) {
        const Conn *oldest = static_cast<const Conn *>(g_data.idle_list.next);
        next = oldest->last_active_ms + g_data.idle_timeout_ms;
    }
    if (!g_data.heap.empty() && g_data.heap[0].val < next) {
        next = g_data.heap[0].val;
    }
    if (next == UINT64_MAX) {
        return -1;
    }
    uint64_t now = monotonic_ms();
    return next <= now ? 0 : static_cast<int>(next - now);
}

void process_timers() {
    uint64_t now = monotonic_ms();
    while (!dlist_empty(&g_data.idle_list)) {
        Conn *conn = static_cast<Conn *>(g_data.idle_list.next);
        if (conn->last_active_ms + g_data.idle_timeout_ms > now) {
            break;  // the list is ordered, so nothing else has expired
        }
        conn_destroy(conn);
    }

    // Expire keys, bounding the work per tick so the event loop stays responsive.
    constexpr size_t kMaxExpirationsPerTick = 2000;
    size_t nworks = 0;
    while (!g_data.heap.empty() && g_data.heap[0].val <= now &&
           nworks++ < kMaxExpirationsPerTick) {
        Entry *entry = static_cast<Entry *>(g_data.heap[0].ref);
        // The heap hands back the exact node, so the keyspace lookup compares by identity.
        hm_delete(&g_data.db, entry, [](const HNode *a, const HNode *b) { return a == b; });
        entry_destroy(entry);
    }
}

// Parses and handles one complete request from the incoming buffer, if present.
// Returns false when more data is needed or the connection must be closed.
bool try_one_request(Conn &conn) {
    if (conn.incoming.size() < 4) {
        return false;
    }
    uint32_t len = 0;
    std::memcpy(&len, conn.incoming.data(), 4);
    if (len > kMaxMsg) {
        conn.want_close = true;
        return false;
    }
    if (conn.incoming.size() < 4 + static_cast<size_t>(len)) {
        return false;
    }

    Args cmd;
    if (!parse_request(conn.incoming.data() + 4, len, cmd)) {
        std::fprintf(stderr, "bad request\n");
        conn.want_close = true;
        return false;
    }

    size_t header = response_begin(conn.outgoing);
    do_request(cmd, conn.outgoing);
    response_end(conn.outgoing, header);

    conn.incoming.consume(4 + len);
    return true;
}

void handle_write(Conn &conn) {
    ssize_t rv = write(conn.fd, conn.outgoing.data(), conn.outgoing.size());
    if (rv < 0 && (errno == EAGAIN || errno == EINTR)) {
        return;
    }
    if (rv < 0) {
        conn.want_close = true;
        return;
    }
    conn.outgoing.consume(static_cast<size_t>(rv));
    if (conn.outgoing.empty()) {
        conn.want_read = true;
        conn.want_write = false;
    }
}

void handle_read(Conn &conn) {
    uint8_t buf[64 * 1024];
    ssize_t rv = read(conn.fd, buf, sizeof(buf));
    if (rv < 0 && (errno == EAGAIN || errno == EINTR)) {
        return;
    }
    if (rv <= 0) {
        conn.want_close = true;  // error or EOF
        return;
    }
    conn.incoming.append(buf, static_cast<size_t>(rv));

    // Pipelining: a single read may contain several requests.
    while (try_one_request(conn)) {
    }

    if (!conn.outgoing.empty()) {
        conn.want_read = false;
        conn.want_write = true;
        // Optimistically write now; the socket is usually ready.
        handle_write(conn);
    }
}

int create_listener(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        die("socket()");
    }
    int val = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        die("bind()");
    }
    set_nonblocking(fd);
    if (listen(fd, SOMAXCONN) != 0) {
        die("listen()");
    }
    return fd;
}

}  // namespace

int main(int argc, char **argv) {
    uint16_t port = kDefaultPort;
    for (int i = 1; i < argc; i += 2) {
        bool has_value = i + 1 < argc;
        if (has_value && std::strcmp(argv[i], "-p") == 0 && parse_port(argv[i + 1], port)) {
            continue;
        }
        int64_t timeout = 0;
        if (has_value && std::strcmp(argv[i], "-t") == 0 && parse_int(argv[i + 1], timeout) &&
            timeout > 0) {
            g_data.idle_timeout_ms = static_cast<uint64_t>(timeout);
            continue;
        }
        std::fprintf(stderr, "usage: %s [-p port] [-t idle_timeout_ms]\n", argv[0]);
        return 1;
    }

    int listen_fd = create_listener(port);
    std::fprintf(stderr, "nanoredis listening on port %u\n", port);

    auto &fd2conn = g_data.fd2conn;
    std::vector<pollfd> poll_args;

    for (;;) {
        poll_args.clear();
        poll_args.push_back({listen_fd, POLLIN, 0});
        for (const auto &conn : fd2conn) {
            if (!conn) {
                continue;
            }
            short events = POLLERR;
            if (conn->want_read) {
                events |= POLLIN;
            }
            if (conn->want_write) {
                events |= POLLOUT;
            }
            poll_args.push_back({conn->fd, events, 0});
        }

        int rv = poll(poll_args.data(), static_cast<nfds_t>(poll_args.size()), next_timer_ms());
        if (rv < 0 && errno == EINTR) {
            continue;
        }
        if (rv < 0) {
            die("poll()");
        }

        if (poll_args[0].revents) {
            if (auto conn = handle_accept(listen_fd)) {
                size_t fd = static_cast<size_t>(conn->fd);
                if (fd2conn.size() <= fd) {
                    fd2conn.resize(fd + 1);
                }
                fd2conn[fd] = std::move(conn);
            }
        }

        for (size_t i = 1; i < poll_args.size(); ++i) {
            short ready = poll_args[i].revents;
            if (ready == 0) {
                continue;
            }
            Conn &conn = *fd2conn[static_cast<size_t>(poll_args[i].fd)];
            conn_touch(conn);
            if (ready & POLLIN) {
                handle_read(conn);
            }
            if (ready & POLLOUT) {
                handle_write(conn);
            }
            if ((ready & POLLERR) || conn.want_close) {
                conn_destroy(&conn);
            }
        }

        process_timers();
    }
}
