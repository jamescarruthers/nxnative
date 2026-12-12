// Network-mode name resolution on Linux / Android (hle_net_resolve.c's getaddrinfo branch): the query, its answers and failures as Horizon's errno / AiErrno, the guest
// core released while it waits, and a Cancel that ends a lookup the resolver has not answered. The system resolver is replaced by a synthetic one that answers when the
// test says. The Apple build's DNS-SD branch is t_net_resolve's; the guest-side checks that do not depend on the query (layouts, hints, services) are there too.
#ifdef __APPLE__
#error "t_net_resolve_linux tests the Linux branch of hle_net_resolve.c; the Apple build's is t_net_resolve"
#endif
#include <netdb.h>
struct addrinfo;
static int fake_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **res);
static void fake_freeaddrinfo(struct addrinfo *list);
#define getaddrinfo fake_getaddrinfo
#define freeaddrinfo fake_freeaddrinfo
#include "../hle_net_resolve.c"
#undef getaddrinfo
#undef freeaddrinfo
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int checks, failed;
#define CHECK(c, what) do { checks++; if (!(c)) { failed++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, what); } } while (0)

// ---------- host services the resolver calls ----------
static dm_net_mode_t g_test_mode = DM_NET_OFF;
dm_net_mode_t dm_net_mode(void) { return g_test_mode; }
int dm_net_enabled(void) { return g_test_mode != DM_NET_OFF; }
static __thread int t_errno;
void dm_sk_set_errno(int error) { t_errno = error; }
static _Atomic int g_wait_depth, g_wait_entries;
void dm_thread_native_wait(int entering) {
    if (entering) { atomic_fetch_add(&g_wait_depth, 1); atomic_fetch_add(&g_wait_entries, 1); }
    else assert(atomic_fetch_sub(&g_wait_depth, 1) > 0);
}
void *guest_sym(const char *name) { return !strcmp(name, "_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_") ? (void *)1 : NULL; }

// ---------- the synthetic resolver: each query blocks until the test answers it ----------
enum { FAKE_MAX = 64, FAKE_ADDRS = 80 };
typedef struct { char name[256]; int answered, code, error, count, family, type; uint32_t addresses[FAKE_ADDRS]; } fake_query;
static fake_query g_queries[FAKE_MAX];
static unsigned g_started, g_freed;
static pthread_mutex_t g_fake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_fake_changed = PTHREAD_COND_INITIALIZER;
static int fake_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    pthread_mutex_lock(&g_fake_lock);
    assert(g_started < FAKE_MAX && name && !service && hints);
    fake_query *q = &g_queries[g_started++];
    snprintf(q->name, sizeof q->name, "%s", name);
    q->family = hints->ai_family; q->type = hints->ai_socktype;
    pthread_cond_broadcast(&g_fake_changed);
    while (!q->answered) pthread_cond_wait(&g_fake_changed, &g_fake_lock);
    *res = NULL;
    struct addrinfo **link = res;
    for (int i = 0; !q->code && i < q->count; i++) {
        struct { struct addrinfo ai; struct sockaddr_in sa; } *node = calloc(1, sizeof *node);
        assert(node);
        node->sa.sin_family = AF_INET; node->sa.sin_addr.s_addr = htonl(q->addresses[i]);
        node->ai.ai_family = AF_INET; node->ai.ai_socktype = SOCK_STREAM; node->ai.ai_addr = (struct sockaddr *)&node->sa; node->ai.ai_addrlen = sizeof node->sa;
        *link = &node->ai; link = &node->ai.ai_next;
    }
    int code = q->code, error = q->error;
    pthread_mutex_unlock(&g_fake_lock);
    errno = error;
    return code;
}
static void fake_freeaddrinfo(struct addrinfo *list) {
    while (list) { struct addrinfo *next = list->ai_next; free(list); list = next; }
    pthread_mutex_lock(&g_fake_lock); g_freed++; pthread_cond_broadcast(&g_fake_changed); pthread_mutex_unlock(&g_fake_lock);
}
static fake_query *wait_started(unsigned n) {   // the n-th query (1-based) once it exists
    struct timespec end; clock_gettime(CLOCK_REALTIME, &end); end.tv_sec += 5;
    pthread_mutex_lock(&g_fake_lock);
    while (g_started < n && !pthread_cond_timedwait(&g_fake_changed, &g_fake_lock, &end)) {}
    fake_query *q = g_started >= n ? &g_queries[n - 1] : NULL;
    pthread_mutex_unlock(&g_fake_lock);
    return q;
}
static unsigned started_count(void) { pthread_mutex_lock(&g_fake_lock); unsigned n = g_started; pthread_mutex_unlock(&g_fake_lock); return n; }
static void answer(fake_query *q, int code, int error, int count, const uint32_t *addresses) {
    pthread_mutex_lock(&g_fake_lock);
    q->code = code; q->error = error; q->count = count;
    if (count) memcpy(q->addresses, addresses, (size_t)count * sizeof *addresses);
    q->answered = 1;
    pthread_cond_broadcast(&g_fake_changed);
    pthread_mutex_unlock(&g_fake_lock);
}
static void wait_waiting(int depth) { for (int i = 0; i < 5000 && atomic_load(&g_wait_depth) < depth; i++) usleep(1000); }
static int threads_idle(void) { for (int i = 0; i < 5000 && atomic_load(&g_res_threads); i++) usleep(1000); return atomic_load(&g_res_threads) == 0; }

static uint32_t entry_address(const nx_hostent *h, int i) { uint32_t v; memcpy(&v, h->addresses[i], 4); return ntohl(v); }
typedef struct { const char *name; uint32_t id; int found, error, count; uint32_t address[4]; } lookup_arg;
static void *lookup(void *p) {
    lookup_arg *a = p; t_errno = 0;
    nx_hostent *h = dm_net_gethostbyname(a->name, a->id);
    a->error = t_errno; a->found = h != NULL;
    if (h) { while (a->count < 4 && h->addresses[a->count]) { a->address[a->count] = entry_address(h, a->count); a->count++; } }
    return NULL;
}
typedef struct { const char *host; int code; void *res; } gai_arg;
static void *gai(void *p) { gai_arg *g = p; g->code = dm_net_getaddrinfo(g->host, "53", NULL, &g->res, DM_NET_AI_MODERN); return NULL; }

int main(void) {
    void *res = NULL;
    // Offline and LAN: no query at all
    g_test_mode = DM_NET_OFF;
    t_errno = 0; CHECK(!dm_net_gethostbyname("127.0.0.1", 0) && t_errno == NX_ENETDOWN_OFFLINE, "offline GetHostByName fails with ENETDOWN");
    CHECK(dm_net_getaddrinfo("127.0.0.1", NULL, NULL, &res, DM_NET_AI_MODERN) == NX_EAI_FAIL && !res, "offline GetAddrInfo fails with EAI_FAIL");
    g_test_mode = DM_NET_LAN;
    t_errno = 0; CHECK(!dm_net_gethostbyname("example.test", 0) && t_errno == NX_ENETDOWN, "LAN rejects an external name with ENETDOWN 100");
    CHECK(dm_net_getaddrinfo("example.test", "53", NULL, &res, DM_NET_AI_MODERN) == NX_EAI_FAIL && !res, "LAN rejects an external GetAddrInfo with EAI_FAIL");
    CHECK(started_count() == 0, "offline and LAN start no query");

    // Online: a numeric address answers without a query
    g_test_mode = DM_NET_ONLINE;
    nx_hostent *h = dm_net_gethostbyname("192.168.1.20", 0);
    CHECK(h && h->family == 2 && h->length == 4 && entry_address(h, 0) == 0xc0a80114 && !h->addresses[1], "numeric hostent");
    CHECK(started_count() == 0 && g_wait_entries == 0, "a numeric address starts no query and no wait");

    // A name: one IPv4 query, repeated addresses kept once, the guest core released while waiting
    lookup_arg a = {"example.test", 0}; pthread_t t; pthread_create(&t, NULL, lookup, &a);
    fake_query *q = wait_started(1);
    CHECK(q && !strcmp(q->name, "example.test") && q->family == AF_INET && q->type == SOCK_STREAM, "a name starts one IPv4 query, one entry per address");
    wait_waiting(1);
    answer(q, 0, 0, 3, (const uint32_t[]){0x0a000001, 0x0a000001, 0x0a000002});
    pthread_join(t, NULL);
    CHECK(a.found && a.count == 2 && a.address[0] == 0x0a000001 && a.address[1] == 0x0a000002, "the answer's two addresses");
    CHECK(threads_idle() && g_freed == 1 && g_wait_entries == 1 && g_wait_depth == 0, "the answer is freed once, the thread ends and the wait balances");

    // Failures: a negative answer leaves the errno as it was; the resolver's timeout is ETIMEDOUT; a system error is its own (Linux = Horizon) number
    a = (lookup_arg){"missing.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(2), EAI_NONAME, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(!a.found && a.error == 0, "EAI_NONAME: NULL, errno untouched");
#ifdef EAI_NODATA
    a = (lookup_arg){"noaddr.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(3), EAI_NODATA, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(!a.found && a.error == 0, "EAI_NODATA (a name without an A record): NULL, errno untouched");
#else
    a = (lookup_arg){"noaddr.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(3), 0, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(!a.found && a.error == 0, "no address: NULL, errno untouched");
#endif
    a = (lookup_arg){"slow.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(4), EAI_AGAIN, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(!a.found && a.error == NX_ETIMEDOUT, "EAI_AGAIN: ETIMEDOUT 110");
    a = (lookup_arg){"down.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(5), EAI_SYSTEM, ENETUNREACH, 0, NULL); pthread_join(t, NULL);
    CHECK(!a.found && a.error == 101, "EAI_SYSTEM with ENETUNREACH: errno 101");
    a = (lookup_arg){"broken.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(6), EAI_FAIL, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(!a.found && a.error == NX_EIO, "EAI_FAIL: EIO");
    uint32_t many_addresses[RES_ADDRESSES + 1];
    for (unsigned i = 0; i <= RES_ADDRESSES; i++) many_addresses[i] = 0x0d000000u + i;
    a = (lookup_arg){"wide.test", 0}; pthread_create(&t, NULL, lookup, &a);
    answer(wait_started(7), 0, 0, RES_ADDRESSES + 1, many_addresses); pthread_join(t, NULL);
    CHECK(!a.found && a.error == NX_EOVERFLOW, "more addresses than a hostent holds: EOVERFLOW, as the Apple build");

    // Cancellation: Cancel ends the lookup that uses its ID at once with ECANCELED, while the resolver still has not answered, and not another lookup
    uint32_t id1 = dm_net_request_cancel_handle(), id2 = dm_net_request_cancel_handle();
    CHECK(id1 && id2 && id1 != id2, "cancel IDs are nonzero and distinct");
    lookup_arg c1 = {"cancel.test", id1}, c2 = {"keep.test", id2}; pthread_t t1, t2;
    pthread_create(&t1, NULL, lookup, &c1); fake_query *q1 = wait_started(8);
    pthread_create(&t2, NULL, lookup, &c2); fake_query *q2 = wait_started(9);
    CHECK(q1 && q2, "both lookups started");
    CHECK(dm_net_cancel(id1) == 0, "Cancel of a running lookup"); pthread_join(t1, NULL);
    CHECK(!c1.found && c1.error == NX_ECANCELED, "the cancelled lookup: NULL, ECANCELED 125, before its resolver answers");
    answer(q2, 0, 0, 1, (const uint32_t[]){0x0a000003}); pthread_join(t2, NULL);
    CHECK(c2.found && c2.address[0] == 0x0a000003, "the other lookup is not cancelled");
    answer(q1, 0, 0, 1, (const uint32_t[]){0x0a000009});   // the cancelled query's late answer is dropped, and its thread ends
    CHECK(threads_idle() && g_wait_depth == 0, "the abandoned lookup's thread ends once its resolver answers");

    // Concurrent lookups answered in reverse order
    enum { N = 8 }; lookup_arg many[N]; pthread_t th[N]; char names[N][16];
    unsigned first = started_count() + 1;
    for (int i = 0; i < N; i++) { snprintf(names[i], sizeof names[i], "host%d.test", i); many[i] = (lookup_arg){names[i], 0}; }
    for (int i = 0; i < N; i++) pthread_create(&th[i], NULL, lookup, &many[i]);
    wait_started(first + N - 1);
    for (int i = N - 1; i >= 0; i--) { fake_query *r = &g_queries[first - 1 + i]; answer(r, 0, 0, 1, (const uint32_t[]){0x0b000000u + (uint32_t)(r->name[4] - '0')}); }
    int all = 1;
    for (int i = 0; i < N; i++) { pthread_join(th[i], NULL); all &= many[i].found && many[i].address[0] == 0x0b000000u + (uint32_t)i; }
    CHECK(all, "each concurrent lookup gets its own answer");

    // GetAddrInfo through the resolver, and its failures as AiErrno
    unsigned next = started_count() + 1;
    gai_arg g = {"dns.test", -1, NULL};
    pthread_create(&t, NULL, gai, &g); answer(wait_started(next), 0, 0, 1, (const uint32_t[]){0x0c000001}); pthread_join(t, NULL);
    CHECK(g.code == 0 && g.res && ntohl(((nx_addr *)((nx_addrinfo *)g.res)->addr)->address) == 0x0c000001 && ntohs(((nx_addr *)((nx_addrinfo *)g.res)->addr)->port) == 53,
          "GetAddrInfo through the resolver");
    dm_net_freeaddrinfo(g.res);
    next = started_count() + 1; g = (gai_arg){"nx.test", -1, NULL}; pthread_create(&t, NULL, gai, &g);
    answer(wait_started(next), EAI_NONAME, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(g.code == NX_EAI_NONAME && !g.res, "no such name: EAI_NONAME 8 (Horizon's, whatever the C library numbers it)");
    next = started_count() + 1; g = (gai_arg){"late.test", -1, NULL}; pthread_create(&t, NULL, gai, &g);
    answer(wait_started(next), EAI_AGAIN, 0, 0, NULL); pthread_join(t, NULL);
    CHECK(g.code == NX_EAI_AGAIN, "a timeout: EAI_AGAIN 2");
    nx_addrinfo hints = {.type = 1}; res = NULL;
    CHECK(dm_net_getaddrinfo(NULL, "http", &hints, &res, DM_NET_AI_MODERN) == 0 && res && ntohs(((nx_addr *)((nx_addrinfo *)res)->addr)->port) == 80,
          "a service name from the system's table, no query");
    dm_net_freeaddrinfo(res);

    CHECK(threads_idle() && g_wait_depth == 0, "every thread ended and every wait balanced");
    printf("t_net_resolve_linux: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
