/* Memory planner for local models (spec §7.2–§7.3).
 *
 * Pure functions over an explicit memory profile so the policy is testable
 * on simulated UMA and discrete-GPU machines. The runtime builds the profile
 * from /proc/meminfo, cgroups and GPU sysfs/nvidia-smi (models.c).
 */
#ifndef ASGEND_MEMPLAN_H
#define ASGEND_MEMPLAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Where model memory comes from. UMA: one pool shared by CPU and GPU. */
typedef enum { MEMPLAN_GPU_NONE, MEMPLAN_GPU_DISCRETE, MEMPLAN_GPU_UMA } MemplanGpuMode;

typedef struct {
    long ram_total_mb;        /* MemTotal or cgroup limit; <0 unknown */
    long ram_available_mb;    /* MemAvailable (page cache counted as reclaimable); <0 unknown */
    long vram_total_mb;       /* discrete: device memory; UMA: firmware carve-out (0 if none) */
    long vram_free_mb;        /* free part of vram_total_mb; <0 unknown */
    MemplanGpuMode gpu_mode;
    long reserve_mb;          /* OS reserve; <0 = automatic */
    int cpus;
} MemplanProfile;

/* KV cache element types accepted by llama.cpp (--cache-type-k/-v). */
typedef enum { MEMPLAN_KV_F32, MEMPLAN_KV_F16, MEMPLAN_KV_Q8_0, MEMPLAN_KV_Q5_1, MEMPLAN_KV_Q5_0,
               MEMPLAN_KV_Q4_1, MEMPLAN_KV_Q4_0 } MemplanKvType;

/* Architecture metadata needed for the KV formula (GGUF or config.json). */
typedef struct {
    uint64_t layers;
    uint64_t kv_heads;
    uint64_t head_dim_k;
    uint64_t head_dim_v;
    MemplanKvType type_k;
    MemplanKvType type_v;
} MemplanKvShape;

typedef struct {
    long weights_mb;              /* size of weights on disk */
    uint64_t kv_bytes_per_token;  /* 0 = unknown -> conservative default */
    bool gpu_offload;             /* layers are offloaded to the GPU */
    const char *tier;             /* ultra-fast | fast | medium | high | decision (4 slots: parallel selections) */
    int max_context_tokens;       /* model/config upper bound; 0 = 131072 */
} MemplanModel;

typedef struct {
    int parallel;
    int context_per_request;
    int context_tokens;           /* parallel * context_per_request */
    long weights_mb;
    long kv_mb;
    long ram_mb;                  /* host memory required */
    long vram_mb;                 /* separate device memory required (discrete only) */
} MemplanPlan;

typedef struct {
    long ram_mb;
    long vram_mb;
} MemplanBudget;

/* A loaded model that may be evicted to make room. */
typedef struct {
    const char *id;
    long ram_mb;
    long vram_mb;
    uint64_t last_used;   /* monotonic tick; smaller = older */
    int active_requests;  /* busy models are never evicted */
    bool pinned;          /* e.g. start_at_boot decision model */
} MemplanLoaded;

double memplan_kv_type_bytes(MemplanKvType type);
bool memplan_kv_type_parse(const char *name, MemplanKvType *type);
/* 2 · n_layers · n_kv_heads · head_dim · bytes(kv) per token (K and V may differ). */
uint64_t memplan_kv_bytes_per_token(const MemplanKvShape *shape);

long memplan_reserve_mb(const MemplanProfile *profile);
int memplan_tier_parallel_cap(const char *tier, int cpus);

/* Memory left for models now (available - reserve) and with no model loaded
   (total - reserve); UMA counts one pool, never RAM + VRAM twice. */
MemplanBudget memplan_budget_now(const MemplanProfile *profile);
MemplanBudget memplan_budget_empty(const MemplanProfile *profile);

/* Context per request: input + expected output + margin, rounded to 512,
   clamped to [2048, max_context]; minimum keeps input + 512 output tokens. */
int memplan_context_for_request(int input_tokens, int expected_output_tokens, int max_context, int *minimum_out);

/* Requirement of one model at a total context (all slots). */
MemplanPlan memplan_requirement(const MemplanModel *model, const MemplanProfile *profile, int context_tokens);
bool memplan_fits(const MemplanPlan *plan, MemplanBudget budget);

/* Largest parallel (up to the tier cap), then the largest context per request
   in [minimum, desired] that fits the budget. Returns false when nothing fits. */
bool memplan_select(const MemplanModel *model, const MemplanProfile *profile, MemplanBudget budget,
                    int desired_context, int minimum_context, MemplanPlan *out);

/* Choose loaded models to evict, least recently used first, until `need` fits
   on top of `budget`. Writes indices into `victims`; returns their count, or
   -1 when even evicting every idle, unpinned model is not enough. */
int memplan_choose_evictions(const MemplanLoaded *loaded, size_t count, MemplanBudget budget,
                             const MemplanPlan *need, size_t *victims, size_t victims_cap);

const char *memplan_gpu_mode_name(MemplanGpuMode mode);

#endif
