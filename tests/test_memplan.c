/* Unit tests for the memory planner (spec §7, regression §16.2.5). */
#include "memplan.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static MemplanProfile uma_64g(void) {
    /* AMD APU: 64 GiB RAM visible to the OS, 4 GiB firmware carve-out, large GTT aperture (not passed: system RAM). */
    return (MemplanProfile){.ram_total_mb = 61440, .ram_available_mb = 40000, .vram_total_mb = 4096,
                            .vram_free_mb = 3000, .gpu_mode = MEMPLAN_GPU_UMA, .reserve_mb = -1, .cpus = 16};
}

static MemplanProfile discrete_24g(void) {
    return (MemplanProfile){.ram_total_mb = 32768, .ram_available_mb = 20000, .vram_total_mb = 24576,
                            .vram_free_mb = 22000, .gpu_mode = MEMPLAN_GPU_DISCRETE, .reserve_mb = -1, .cpus = 8};
}

static void test_kv_formula(void) {
    /* Llama-3-8B: 32 layers, 8 KV heads, head_dim 128, f16: 2*32*8*128*2 bytes. */
    MemplanKvShape shape = {.layers = 32, .kv_heads = 8, .head_dim_k = 128, .type_k = MEMPLAN_KV_F16, .type_v = MEMPLAN_KV_F16};
    assert(memplan_kv_bytes_per_token(&shape) == 2U * 32U * 8U * 128U * 2U);
    shape.type_k = shape.type_v = MEMPLAN_KV_Q8_0;
    assert(memplan_kv_bytes_per_token(&shape) == 69632U); /* 34 bytes per 32 elements */
    shape.type_v = MEMPLAN_KV_F16;  /* mixed K/V types */
    assert(memplan_kv_bytes_per_token(&shape) == (uint64_t)(32 * 8 * (128 * 34.0 / 32.0 + 128 * 2.0)));
    MemplanKvType type;
    assert(memplan_kv_type_parse("q4_0", &type) && type == MEMPLAN_KV_Q4_0);
    assert(!memplan_kv_type_parse("q3", &type));
    MemplanKvShape empty = {0};
    assert(memplan_kv_bytes_per_token(&empty) == 0);
}

static void test_reserve_and_tiers(void) {
    MemplanProfile p = {.ram_total_mb = 16384, .reserve_mb = -1};
    assert(memplan_reserve_mb(&p) == 2048);
    p.ram_total_mb = 65536;
    assert(memplan_reserve_mb(&p) == 4096);   /* capped */
    p.ram_total_mb = 2048;
    assert(memplan_reserve_mb(&p) == 682);    /* at most a third on tiny machines */
    p.reserve_mb = 1500;
    assert(memplan_reserve_mb(&p) == 1500);   /* configured reserve wins */
    assert(memplan_tier_parallel_cap("high", 16) == 1);
    assert(memplan_tier_parallel_cap("decision", 16) == 4);
    assert(memplan_tier_parallel_cap("medium", 16) == 2);
    assert(memplan_tier_parallel_cap("fast", 16) == 3);
    assert(memplan_tier_parallel_cap("ultra-fast", 16) == 8);
    assert(memplan_tier_parallel_cap("ultra-fast", 2) == 4);
}

/* Regression §16.2.5: on UMA the pool is counted once. */
static void test_uma_single_pool(void) {
    MemplanProfile uma = uma_64g();
    MemplanBudget now = memplan_budget_now(&uma);
    assert(now.vram_mb == 0);
    assert(now.ram_mb == 40000 + 3000 - 4096);        /* MemAvailable + free carve-out - reserve */
    MemplanBudget empty = memplan_budget_empty(&uma);
    assert(empty.ram_mb == 61440 + 4096 - 4096);

    MemplanModel model = {.weights_mb = 8000, .kv_bytes_per_token = 131072, .gpu_offload = true, .tier = "medium"};
    MemplanPlan plan = memplan_requirement(&model, &uma, 8192);
    assert(plan.vram_mb == 0);                         /* nothing charged to a separate GPU pool */
    assert(plan.kv_mb == 1024);
    assert(plan.ram_mb == 8000 + 400 + 1024);          /* weights + overhead + KV, once */

    MemplanProfile discrete = discrete_24g();
    MemplanPlan split = memplan_requirement(&model, &discrete, 8192);
    assert(split.vram_mb == 8000 * 4 / 5 + 1024 * 3 / 4);
    assert(split.ram_mb == 8000 / 5 + 1024 / 4 + 384);
    MemplanBudget dnow = memplan_budget_now(&discrete);
    assert(dnow.vram_mb == 22000 && dnow.ram_mb == 20000 - 4096);
}

static void test_auto_context(void) {
    int minimum = 0;
    int desired = memplan_context_for_request(3000, 0, 0, &minimum);
    assert(minimum == 3584 && desired == 5120);
    desired = memplan_context_for_request(100, 0, 0, &minimum);
    assert(minimum == 2048 && desired == 3072);
    desired = memplan_context_for_request(20000, 8000, 16384, &minimum);
    assert(desired == 16384 && minimum == 16384);       /* clamped by the configured upper bound */
    desired = memplan_context_for_request(10000, 6000, 0, &minimum);
    assert(minimum == 10752 && desired == 17408);       /* expected output counts */
}

static void test_selection_and_oom(void) {
    MemplanProfile p = {.ram_total_mb = 16384, .ram_available_mb = 14000, .gpu_mode = MEMPLAN_GPU_NONE, .reserve_mb = -1, .cpus = 8};
    MemplanBudget budget = memplan_budget_now(&p);      /* 14000 - 2048 */
    MemplanModel fast = {.weights_mb = 2000, .kv_bytes_per_token = 65536, .tier = "fast"};
    MemplanPlan plan;
    assert(memplan_select(&fast, &p, budget, 8192, 4096, &plan));
    assert(plan.parallel == 3 && plan.context_per_request == 8192);

    MemplanModel medium = {.weights_mb = 8000, .kv_bytes_per_token = 131072, .tier = "medium"};
    assert(memplan_select(&medium, &p, budget, 16384, 4096, &plan));
    assert(plan.parallel == 2 && plan.ram_mb <= budget.ram_mb);
    assert(plan.context_per_request < 16384 && plan.context_per_request >= 4096); /* context shrinks before parallel */

    MemplanModel huge = {.weights_mb = 20000, .kv_bytes_per_token = 131072, .tier = "high"};
    assert(!memplan_select(&huge, &p, budget, 8192, 2048, &plan));               /* out of memory */
    assert(!memplan_select(&huge, &p, memplan_budget_empty(&p), 8192, 2048, &plan));

    MemplanModel capped = {.weights_mb = 1000, .kv_bytes_per_token = 1024, .tier = "high", .max_context_tokens = 4096};
    assert(memplan_select(&capped, &p, budget, 65536, 2048, &plan));
    assert(plan.parallel == 1 && plan.context_per_request == 4096);
}

static void test_lru_evictions(void) {
    MemplanLoaded loaded[] = {
        {.id = "old-idle", .ram_mb = 3000, .last_used = 10},
        {.id = "busy", .ram_mb = 9000, .last_used = 1, .active_requests = 1},
        {.id = "newer-idle", .ram_mb = 4000, .last_used = 50},
        {.id = "pinned", .ram_mb = 5000, .last_used = 2, .pinned = true},
    };
    MemplanPlan need = {.ram_mb = 6000};
    size_t victims[4];
    int n = memplan_choose_evictions(loaded, 4, (MemplanBudget){.ram_mb = 3000}, &need, victims, 4);
    assert(n == 1 && victims[0] == 0);                  /* oldest idle first */
    n = memplan_choose_evictions(loaded, 4, (MemplanBudget){.ram_mb = 0}, &need, victims, 4);
    assert(n == 2 && victims[0] == 0 && victims[1] == 2);
    need.ram_mb = 20000;
    assert(memplan_choose_evictions(loaded, 4, (MemplanBudget){.ram_mb = 0}, &need, victims, 4) == -1);
    need.ram_mb = 100;
    assert(memplan_choose_evictions(loaded, 4, (MemplanBudget){.ram_mb = 500}, &need, victims, 4) == 0);
}

/* Mixed-tier queue on a 32 GiB UMA machine: keeping models warm with LRU
   eviction must cause fewer cold starts than unloading after every request. */
typedef struct { const char *id; MemplanModel model; bool loaded; uint64_t last_used; long ram_mb; } SimModel;

static int simulate(const char *sequence, bool unload_after_use) {
    MemplanProfile p = {.ram_total_mb = 32768, .ram_available_mb = 30000, .gpu_mode = MEMPLAN_GPU_UMA, .reserve_mb = 2048, .cpus = 8};
    SimModel models[] = {
        {"H", {.weights_mb = 14000, .kv_bytes_per_token = 131072, .tier = "high"}, false, 0, 0},
        {"M", {.weights_mb = 7000, .kv_bytes_per_token = 98304, .tier = "medium"}, false, 0, 0},
        {"F", {.weights_mb = 3000, .kv_bytes_per_token = 65536, .tier = "fast"}, false, 0, 0},
    };
    int cold_starts = 0;
    uint64_t tick = 0;
    for (const char *c = sequence; *c; ++c) {
        SimModel *m = NULL;
        for (size_t i = 0; i < 3; ++i) if (models[i].id[0] == *c) m = &models[i];
        ++tick;
        if (!m->loaded) {
            long used = 0;
            MemplanLoaded loaded[3];
            size_t count = 0, index_of[3];
            for (size_t i = 0; i < 3; ++i)
                if (models[i].loaded) { used += models[i].ram_mb; index_of[count] = i;
                    loaded[count++] = (MemplanLoaded){.id = models[i].id, .ram_mb = models[i].ram_mb, .last_used = models[i].last_used}; }
            MemplanProfile now = p;
            now.ram_available_mb = p.ram_available_mb - used;
            MemplanPlan plan;
            assert(memplan_select(&m->model, &p, memplan_budget_empty(&p), 8192, 4096, &plan));
            size_t victims[3];
            int n = memplan_choose_evictions(loaded, count, memplan_budget_now(&now), &plan, victims, 3);
            assert(n >= 0);
            for (int v = 0; v < n; ++v) models[index_of[victims[v]]].loaded = false;
            m->loaded = true;
            m->ram_mb = plan.ram_mb;
            ++cold_starts;
        }
        m->last_used = tick;
        if (unload_after_use) m->loaded = false;
    }
    return cold_starts;
}

static void test_mixed_tier_queue(void) {
    const char *sequence = "FFMFHFFMMFHFMF";
    int lru = simulate(sequence, false);
    int naive = simulate(sequence, true);
    assert(naive == (int)strlen(sequence));
    assert(lru < naive / 2);
    printf("mixed-tier queue: %d cold starts with LRU vs %d when unloading after use\n", lru, naive);
}

int main(void) {
    test_kv_formula();
    test_reserve_and_tiers();
    test_uma_single_pool();
    test_auto_context();
    test_selection_and_oom();
    test_lru_evictions();
    test_mixed_tier_queue();
    puts("memplan tests passed");
    return 0;
}
