/* Memory planner for local models (spec §7.2–§7.3). See include/memplan.h. */
#include "memplan.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MEMPLAN_DEFAULT_KV_BYTES_PER_TOKEN UINT64_C(262144) /* conservative when metadata is unknown */
#define MEMPLAN_RUNTIME_OVERHEAD_MB 384L
#define MEMPLAN_MAX_CONTEXT 131072
#define MEMPLAN_UNKNOWN_BUDGET (LONG_MAX / 4)

static long add_mb(long a, long b) { return a > LONG_MAX - b ? LONG_MAX : a + b; }
static long max_mb(long a, long b) { return a > b ? a : b; }

double memplan_kv_type_bytes(MemplanKvType type) {
    /* Bytes per element including block scales (ggml block layouts). */
    switch (type) {
        case MEMPLAN_KV_F32: return 4.0;
        case MEMPLAN_KV_F16: return 2.0;
        case MEMPLAN_KV_Q8_0: return 34.0 / 32.0;
        case MEMPLAN_KV_Q5_1: return 24.0 / 32.0;
        case MEMPLAN_KV_Q5_0: return 22.0 / 32.0;
        case MEMPLAN_KV_Q4_1: return 20.0 / 32.0;
        case MEMPLAN_KV_Q4_0: return 18.0 / 32.0;
    }
    return 2.0;
}

bool memplan_kv_type_parse(const char *name, MemplanKvType *type) {
    static const struct { const char *name; MemplanKvType type; } types[] = {
        {"f32", MEMPLAN_KV_F32}, {"f16", MEMPLAN_KV_F16}, {"bf16", MEMPLAN_KV_F16}, {"q8_0", MEMPLAN_KV_Q8_0},
        {"q5_1", MEMPLAN_KV_Q5_1}, {"q5_0", MEMPLAN_KV_Q5_0}, {"q4_1", MEMPLAN_KV_Q4_1}, {"q4_0", MEMPLAN_KV_Q4_0},
    };
    for (size_t i = 0; name && i < sizeof(types) / sizeof(types[0]); ++i)
        if (strcasecmp(name, types[i].name) == 0) { *type = types[i].type; return true; }
    return false;
}

uint64_t memplan_kv_bytes_per_token(const MemplanKvShape *shape) {
    if (!shape || !shape->layers || !shape->kv_heads || !shape->head_dim_k) return 0;
    uint64_t head_dim_v = shape->head_dim_v ? shape->head_dim_v : shape->head_dim_k;
    double per_layer = (double)shape->kv_heads * ((double)shape->head_dim_k * memplan_kv_type_bytes(shape->type_k) +
                                                  (double)head_dim_v * memplan_kv_type_bytes(shape->type_v));
    double total = per_layer * (double)shape->layers;
    if (total <= 0.0 || total > (double)(UINT64_C(64) * 1024 * 1024)) return 0;
    return (uint64_t)(total + 0.5);
}

long memplan_reserve_mb(const MemplanProfile *profile) {
    if (profile->reserve_mb >= 0) return profile->reserve_mb;
    long total = profile->ram_total_mb;
    if (total <= 0) return 768;
    long reserve = total / 8;             /* ~12.5% for the OS and page cache */
    if (reserve < 768) reserve = 768;
    if (reserve > 4096) reserve = 4096;
    if (reserve > total / 3) reserve = total / 3;
    return reserve;
}

int memplan_tier_parallel_cap(const char *tier, int cpus) {
    if (!tier || !*tier) return 2;
    /* The decision model serves the four parallel profile selections (spec §4.3). */
    if (!strcasecmp(tier, "decision")) return 4;
    if (!strcasecmp(tier, "high") || !strcasecmp(tier, "large") || !strcasecmp(tier, "analysis")) return 1;
    if (!strcasecmp(tier, "medium")) return 2;
    if (!strcasecmp(tier, "fast")) return 3;
    if (!strcasecmp(tier, "ultra-fast") || !strcasecmp(tier, "ultrafast") || !strcasecmp(tier, "ultra_fast")) {
        if (cpus < 4) return 4;
        return cpus > 8 ? 8 : cpus;
    }
    return 2;
}

MemplanBudget memplan_budget_now(const MemplanProfile *profile) {
    long reserve = memplan_reserve_mb(profile);
    MemplanBudget budget = {.ram_mb = MEMPLAN_UNKNOWN_BUDGET, .vram_mb = 0};
    if (profile->ram_available_mb >= 0) {
        long pool = profile->ram_available_mb;
        /* A UMA carve-out is invisible to MemAvailable, so it is added once;
           GTT/shared apertures are system RAM and are never added again. */
        if (profile->gpu_mode == MEMPLAN_GPU_UMA && profile->vram_free_mb > 0) pool = add_mb(pool, profile->vram_free_mb);
        budget.ram_mb = max_mb(0, pool - reserve);
    }
    if (profile->gpu_mode == MEMPLAN_GPU_DISCRETE) budget.vram_mb = profile->vram_free_mb >= 0 ? profile->vram_free_mb : MEMPLAN_UNKNOWN_BUDGET;
    return budget;
}

MemplanBudget memplan_budget_empty(const MemplanProfile *profile) {
    long reserve = memplan_reserve_mb(profile);
    MemplanBudget budget = {.ram_mb = MEMPLAN_UNKNOWN_BUDGET, .vram_mb = 0};
    if (profile->ram_total_mb > 0) {
        long pool = profile->ram_total_mb;
        if (profile->gpu_mode == MEMPLAN_GPU_UMA && profile->vram_total_mb > 0) pool = add_mb(pool, profile->vram_total_mb);
        budget.ram_mb = max_mb(0, pool - reserve);
    }
    if (profile->gpu_mode == MEMPLAN_GPU_DISCRETE) budget.vram_mb = profile->vram_total_mb > 0 ? profile->vram_total_mb : MEMPLAN_UNKNOWN_BUDGET;
    return budget;
}

static int round_up(long value, int unit) {
    long rounded = ((value + unit - 1) / unit) * unit;
    return rounded > INT_MAX ? INT_MAX : (int)rounded;
}

int memplan_context_for_request(int input_tokens, int expected_output_tokens, int max_context, int *minimum_out) {
    if (max_context <= 0 || max_context > MEMPLAN_MAX_CONTEXT) max_context = MEMPLAN_MAX_CONTEXT;
    if (max_context < 2048) max_context = 2048;
    int bucket = round_up(input_tokens < 512 ? 512 : input_tokens, 512);
    int minimum = round_up((long)bucket + 512, 512);
    if (minimum < 2048) minimum = 2048;
    if (minimum > max_context) minimum = max_context;
    long extra = expected_output_tokens > 0 ? expected_output_tokens : 0;
    if (extra < bucket / 4) extra = bucket / 4;
    if (extra < 1024) extra = 1024;
    int desired = round_up((long)bucket + extra + 1024, 1024);
    if (desired < minimum) desired = minimum;
    if (desired > max_context) desired = max_context;
    if (minimum_out) *minimum_out = minimum;
    return desired;
}

MemplanPlan memplan_requirement(const MemplanModel *model, const MemplanProfile *profile, int context_tokens) {
    MemplanPlan plan = {.parallel = 1, .context_per_request = context_tokens, .context_tokens = context_tokens};
    uint64_t per_token = model->kv_bytes_per_token ? model->kv_bytes_per_token : MEMPLAN_DEFAULT_KV_BYTES_PER_TOKEN;
    uint64_t kv_bytes = (uint64_t)(context_tokens > 0 ? context_tokens : 0) * per_token;
    plan.weights_mb = model->weights_mb > 0 ? model->weights_mb : 1024;
    plan.kv_mb = (long)((kv_bytes + UINT64_C(1048575)) / UINT64_C(1048576));
    if (profile->gpu_mode == MEMPLAN_GPU_DISCRETE && model->gpu_offload) {
        /* Most weights and KV live in device memory; the host keeps the rest plus runtime buffers. */
        plan.vram_mb = add_mb(plan.weights_mb * 4 / 5, plan.kv_mb * 3 / 4);
        plan.ram_mb = add_mb(add_mb(plan.weights_mb / 5, plan.kv_mb / 4), MEMPLAN_RUNTIME_OVERHEAD_MB);
    } else {
        /* CPU-only or UMA: weights and KV share one pool. */
        long overhead = max_mb(MEMPLAN_RUNTIME_OVERHEAD_MB, plan.weights_mb / 20);
        plan.ram_mb = add_mb(add_mb(plan.weights_mb, overhead), plan.kv_mb);
        plan.vram_mb = 0;
    }
    return plan;
}

bool memplan_fits(const MemplanPlan *plan, MemplanBudget budget) {
    return plan->ram_mb <= budget.ram_mb && (plan->vram_mb <= 0 || plan->vram_mb <= budget.vram_mb);
}

bool memplan_select(const MemplanModel *model, const MemplanProfile *profile, MemplanBudget budget,
                    int desired_context, int minimum_context, MemplanPlan *out) {
    int max_context = model->max_context_tokens > 0 ? model->max_context_tokens : MEMPLAN_MAX_CONTEXT;
    if (minimum_context < 2048) minimum_context = 2048;
    if (minimum_context > max_context) minimum_context = max_context;
    if (desired_context > max_context) desired_context = max_context;
    if (desired_context < minimum_context) desired_context = minimum_context;
    int cap = memplan_tier_parallel_cap(model->tier, profile->cpus);
    /* Parallel slots first (throughput), then the largest per-request context. */
    for (int parallel = cap; parallel >= 1; --parallel) {
        for (int per_request = desired_context;; per_request -= 512) {
            if (per_request < minimum_context) per_request = minimum_context;
            if (per_request <= INT_MAX / parallel) {
                MemplanPlan plan = memplan_requirement(model, profile, per_request * parallel);
                plan.parallel = parallel;
                plan.context_per_request = per_request;
                if (memplan_fits(&plan, budget)) { *out = plan; return true; }
            }
            if (per_request == minimum_context) break;
        }
    }
    return false;
}

int memplan_choose_evictions(const MemplanLoaded *loaded, size_t count, MemplanBudget budget,
                             const MemplanPlan *need, size_t *victims, size_t victims_cap) {
    size_t chosen = 0;
    bool used[256] = {false};
    if (count > sizeof(used) / sizeof(used[0])) count = sizeof(used) / sizeof(used[0]);
    while (!memplan_fits(need, budget)) {
        size_t best = count;
        for (size_t i = 0; i < count; ++i) {
            if (used[i] || loaded[i].active_requests > 0 || loaded[i].pinned) continue;
            if (best == count || loaded[i].last_used < loaded[best].last_used) best = i;
        }
        if (best == count || chosen == victims_cap) return -1;
        used[best] = true;
        victims[chosen++] = best;
        budget.ram_mb = add_mb(budget.ram_mb, loaded[best].ram_mb);
        budget.vram_mb = add_mb(budget.vram_mb, loaded[best].vram_mb);
    }
    return (int)chosen;
}

const char *memplan_gpu_mode_name(MemplanGpuMode mode) {
    switch (mode) {
        case MEMPLAN_GPU_DISCRETE: return "discrete";
        case MEMPLAN_GPU_UMA: return "uma";
        default: return "none";
    }
}
