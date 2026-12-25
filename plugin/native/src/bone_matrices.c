/* The task that uploads a model part's bone matrices: world x bone x inverse bind pose for every bone. The game does
 * one bone at a time through nested calls; this does two at once with AVX, to the same bits.
 * docs/research/engine-patches.md, "Bone matrices". */
#include "game_structs.h"
#include "patch.h"

#include <immintrin.h>
#include <math.h>

#define AVX __attribute__((target("avx")))
#define AVX_INLINE AVX __attribute__((always_inline)) static inline

static SRWLOCK g_lock = SRWLOCK_INIT;
static BoneStats g_stats;
static volatile LONG g_verify;
static uint8_t *g_vtable_slot;

/* The game's functions and data, found through the code of the task. */
static void (*g_original)(ModelPart *part);
static float *(*g_map)(Buffer *buffer, int offset, int size, int mode);
static void (*g_unmap)(Buffer *buffer);
static void (*g_rotation_matrix)(float *matrix, const float *quaternion);
static void (*g_multiply)(float *result, const float *a, const float *b);
static calculate_fn g_calculate;
static uint8_t *const *g_render_manager;
static const uint32_t *g_d3d_index;
static const Transform *g_identity;
static const float *g_world_without_view;

static Buffer *current_buffer(const ModelPart *part)
{
    return part->buffers[(*g_render_manager)[MANAGER_FRAME_PARITY]];
}

/* `bone` is wide on purpose: GCC spills a uint16_t with a 2-byte store and an 8-byte load, a stall on every bone. */
static inline const Transform *model_transform(const PartialSkeleton *partials, size_t bone)
{
    HavokPose *pose = partials[bone >> 12].pose;
    bone &= 0xfff;
    if (__builtin_expect(!pose, 0))
        return g_identity;
    if (__builtin_expect(pose->flags[bone] & MODEL_DIRTY, 0))
        return g_calculate(pose, (int)bone);
    return &pose->model[bone];
}

/* Each register holds two bones, one in each half. All of this keeps the order of the game's operations, and its
 * products with 0 and 1, because they decide the rounding and the sign of zeros. FMA would round differently. */
#define SHUFFLE(a, b, x, y, z, w) _mm256_shuffle_ps((a), (b), _MM_SHUFFLE((w), (z), (y), (x)))
#define SPLAT(a, lane) SHUFFLE(a, a, lane, lane, lane, lane)
#define BOTH(x, y, z, w) _mm256_setr_ps((x), (y), (z), (w), (x), (y), (z), (w))
#define LANE_0 0x11 /* blend mask */

AVX_INLINE __m256 add(__m256 a, __m256 b)
{
    return _mm256_add_ps(a, b);
}

AVX_INLINE __m256 mul(__m256 a, __m256 b)
{
    return _mm256_mul_ps(a, b);
}

AVX_INLINE __m256 load_pair(const float *low, const float *high)
{
    return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(low)), _mm_loadu_ps(high), 1);
}

AVX_INLINE void rotation_columns(__m256 q, __m256 columns[3])
{
    const __m256 one = BOTH(1, 0, 0, 0);
    const __m256 negate_xzw = BOTH(-0.0f, 0.0f, -0.0f, -0.0f), negate_yzw = BOTH(0.0f, -0.0f, -0.0f, -0.0f);
    __m256 q2 = add(q, q);
    __m256 xx = mul(q, q2);                                                 /* lane 0 */
    __m256 a = mul(SHUFFLE(q2, q2, 1, 1, 2, 2), SHUFFLE(q, q, 1, 0, 0, 1)); /* yy xy xz yz */
    __m256 b = mul(SHUFFLE(q, q, 2, 3, 3, 3), SHUFFLE(q2, q2, 2, 2, 1, 0)); /* zz wz wy wx */
    __m256 z_diagonal = _mm256_sub_ps(_mm256_sub_ps(one, xx), a);           /* lane 0 */
    a = _mm256_xor_ps(a, negate_yzw);
    b = _mm256_xor_ps(b, negate_xzw);
    b = _mm256_blend_ps(b, add(b, one), LANE_0); /* adding 0 to the others would turn -0 into 0 */
    __m256 mixed = _mm256_sub_ps(_mm256_xor_ps(negate_yzw, b), _mm256_blend_ps(a, xx, LANE_0));
    columns[0] = _mm256_sub_ps(b, a);
    columns[1] = SHUFFLE(mixed, mixed, 1, 0, 3, 2);
    columns[2] = SHUFFLE(SHUFFLE(columns[1], columns[0], 2, 3, 2, 3), z_diagonal, 1, 3, 0, 2);
}

/* columns * scale, where the game makes `scale` a column of a diagonal matrix. */
AVX_INLINE __m256 scaled_column(const __m256 columns[3], __m256 scale)
{
    return add(add(mul(SPLAT(scale, 1), columns[1]), mul(SPLAT(scale, 0), columns[0])),
               mul(SPLAT(scale, 2), columns[2]));
}

/* Stores the rows a, b, c of two matrices by columns: a0 b0 c0 a1 | b1 c1 a2 b2 | c2 a3 b3 c3. */
AVX_INLINE void store_transposed(const __m256 rows[3], float *low, float *high)
{
    __m256 ab_low = _mm256_unpacklo_ps(rows[0], rows[1]), ab_high = _mm256_unpackhi_ps(rows[0], rows[1]), c = rows[2];
    __m256 out0 = SHUFFLE(ab_low, SHUFFLE(c, ab_low, 0, 0, 2, 2), 0, 1, 0, 2);
    __m256 out1 = SHUFFLE(SHUFFLE(ab_low, c, 3, 3, 1, 1), ab_high, 0, 2, 0, 1);
    __m256 out2 = SHUFFLE(SHUFFLE(c, ab_high, 2, 2, 2, 2), SHUFFLE(ab_high, c, 3, 3, 3, 3), 0, 2, 0, 2);
    _mm_storeu_ps(low, _mm256_castps256_ps128(out0));
    _mm_storeu_ps(low + 4, _mm256_castps256_ps128(out1));
    _mm_storeu_ps(low + 8, _mm256_castps256_ps128(out2));
    if (high) {
        _mm_storeu_ps(high, _mm256_extractf128_ps(out0, 1));
        _mm_storeu_ps(high + 4, _mm256_extractf128_ps(out1, 1));
        _mm_storeu_ps(high + 8, _mm256_extractf128_ps(out2, 1));
    }
}

AVX __attribute__((noinline)) static void compute_bones(const ModelPart *part, const PartialSkeleton *partials,
                                                        const float world[16], float *out)
{
    const __m256 unit_x = BOTH(1, 0, 0, 0), unit_y = BOTH(0, 1, 0, 0), unit_z = BOTH(0, 0, 1, 0),
                 unit_w = BOTH(0, 0, 0, 1);
    __m256 world_x[3], world_y[3], world_z[3], world_w[3];
    for (int row = 0; row < 3; row++) {
        world_x[row] = _mm256_set1_ps(world[row]);
        world_y[row] = _mm256_set1_ps(world[4 + row]);
        world_z[row] = _mm256_set1_ps(world[8 + row]);
        world_w[row] = mul(unit_w, _mm256_set1_ps(world[12 + row]));
    }
    const uint16_t *bones = part->bones;
    const float *bind = part->inverse_binds;
    size_t count = part->bone_count;
    for (size_t i = 0; i < count; i += 2, bind += 24, out += 24) {
        bool pair = i + 1 < count;
        const Transform *bone = model_transform(partials, bones[i]);
        /* Calculating the second bone never changes the first, which is up to date by now. */
        const Transform *bone2 = pair ? model_transform(partials, bones[i + 1]) : bone;
        const float *bind2 = pair ? bind + 12 : bind;

        __m256 rotation[3];
        rotation_columns(load_pair(bone->rotation, bone2->rotation), rotation);
        __m256 scale = load_pair(bone->scale, bone2->scale);
        __m256 column0 = scaled_column(rotation, mul(scale, unit_x));
        __m256 column1 = scaled_column(rotation, mul(scale, unit_y));
        __m256 column2 = scaled_column(rotation, mul(scale, unit_z));
        __m256 column3 = load_pair(bone->position, bone2->position);

        __m256 xy01 = _mm256_unpacklo_ps(column0, column1), xy23 = _mm256_unpacklo_ps(column2, column3);
        __m256 zw01 = _mm256_unpackhi_ps(column0, column1), zw23 = _mm256_unpackhi_ps(column2, column3);
        __m256 bone_x = SHUFFLE(xy01, xy23, 0, 1, 0, 1), bone_y = SHUFFLE(xy01, xy23, 2, 3, 2, 3);
        __m256 bone_z = SHUFFLE(zw01, zw23, 0, 1, 0, 1);
        __m256 bind_x = load_pair(bind, bind2), bind_y = load_pair(bind + 4, bind2 + 4);
        __m256 bind_z = load_pair(bind + 8, bind2 + 8);

        __m256 rows[3];
#pragma GCC unroll 3
        for (int row = 0; row < 3; row++) {
            __m256 posed = add(add(world_w[row], mul(bone_z, world_z[row])),
                               add(mul(bone_y, world_y[row]), mul(bone_x, world_x[row])));
            rows[row] = add(add(mul(bind_x, SPLAT(posed, 0)), mul(bind_y, SPLAT(posed, 1))),
                            add(mul(bind_z, SPLAT(posed, 2)), mul(unit_w, SPLAT(posed, 3))));
        }
        store_transposed(rows, out, pair ? out + 12 : NULL);
    }
}

static void world_matrix(const ModelPart *part, float world[16])
{
    const View *view = (const View *)*g_render_manager + part->view;
    const uint8_t *camera = view->slots[part->view_slot].camera;
    if (!camera) {
        memcpy(world, g_world_without_view, 16 * sizeof(float));
        return;
    }
    const Transform *transform = &part->transform;
    _Alignas(16) float local[16] = {0}, camera_matrix[16];
    local[0] = transform->scale[0];
    local[5] = transform->scale[1];
    local[10] = transform->scale[2];
    g_rotation_matrix(local, transform->rotation);
    for (int i = 0; i < 3; i++)
        local[12 + i] += transform->position[i];
    memcpy(camera_matrix, camera + 0x10, sizeof(camera_matrix));
    g_multiply(world, local, camera_matrix);
}

static void compute_part(const ModelPart *part, const PartialSkeleton *partials, float *out)
{
    _Alignas(16) float world[16];
    world_matrix(part, world);
    compute_bones(part, partials, world, out);
}

static bool same_bits_or_both_nan(const float *a, const float *b, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (memcmp(&a[i], &b[i], sizeof(float)) != 0 && !(isnan(a[i]) && isnan(b[i])))
            return false;
    return true;
}

/* Lets the game's task do the work and compares ours with it. */
static void upload_and_verify(ModelPart *part)
{
    const PartialSkeleton *partials = part->partials;
    Buffer *buffer = current_buffer(part);
    g_original(part);
    if (!buffer || !buffer->d3d_buffers[*g_d3d_index])
        return; /* the game could not map it: buffer->mapped is from an earlier call */
    const float *expected = buffer->flags & BUFFER_IS_DYNAMIC ? buffer->mapped : buffer->staging;
    if (!expected)
        return;
    count_atomic(&g_stats.parts, 1);
    count_atomic(&g_stats.bones, part->bone_count);
    size_t floats = (size_t)part->bone_count * 12;
    float *ours = floats ? HeapAlloc(GetProcessHeap(), 0, floats * sizeof(float)) : NULL;
    if (!ours)
        return;
    compute_part(part, partials, ours);
    count_atomic(&g_stats.verified, 1);
    if (!same_bits_or_both_nan(ours, expected, floats))
        count_atomic(&g_stats.mismatches, 1);
    HeapFree(GetProcessHeap(), 0, ours);
}

static void refresh_from_skeleton(ModelPart *part)
{
    const Skeleton *skeleton = part->skeleton;
    memcpy(part->transform.position, skeleton->transform.position, 3 * sizeof(float));
    memcpy(part->transform.rotation, skeleton->transform.rotation, 4 * sizeof(float));
    memcpy(part->transform.scale, skeleton->transform.scale, 3 * sizeof(float));
    part->partials = skeleton->partials;
    part->partial_count = skeleton->partial_count;
}

EXPORT void xp_upload_bone_matrices(ModelPart *part)
{
    if (g_verify) {
        upload_and_verify(part);
        return;
    }
    const PartialSkeleton *partials = part->partials; /* the game reads it before the refresh, too */
    part->previously_changed = part->changed;
    part->changed = 0;
    Buffer *buffer = current_buffer(part);
    if (!buffer)
        return;
    float *out = g_map(buffer, 0, 0, 2);
    if (part->skeleton)
        refresh_from_skeleton(part);
    if (!out)
        return;
    compute_part(part, partials, out);
    g_unmap(buffer);
}

static const CodeCheck k_upload = {
    0x1a3b9cde0f2d657d,
    0x620,
    {0x1f, 0x60, 0x9a, 0x13b, 0x1d8, 0x21e, 0x227, 0x22e, 0x23a, 0x245, 0x27b, 0x2f4, 0x357, 0x363, 0x5b8, 0x601}};
static const CodeCheck k_map = {0x8a366e8ad56994ea, 0xba, {0x37, 0x69, 0x85}};
/* What compute_bones replaces: hkQsTransformf::get4x4ColumnMajor and the three functions it calls. */
static const CodeCheck k_get_4x4 = {0x65e1c4131ab14a6b, 0xbc, {0x20, 0x3b, 0x4a, 0x51, 0x65, 0xa7}};
static const CodeCheck k_get_rotation = {0x9b7fd48dbca17499, 0x91, {0x07, 0x37, 0x4f, 0x6b}};
static const CodeCheck k_multiply_3x3 = {0xb299b082734e489d, 0x53, {0}};
static const CodeCheck k_set_4x4 = {0xa40d7cd68c4053cc, 0x4b, {0x15}};

static bool holds(const uint8_t *at, float x, float y, float z, float w)
{
    float expected[4] = {x, y, z, w};
    return memcmp(at, expected, sizeof(expected)) == 0;
}

static bool code_is_known(uint8_t *upload)
{
    if (!code_matches(upload, &k_upload) || !code_matches(target_of(upload, 0x9a), &k_map))
        return false;
    uint8_t *no_view = target_of(upload, 0x227);
    float one = 1;
    if (target_of(upload, 0x13b) != target_of(upload, 0x60) || target_of(upload, 0x22e) != no_view + 16
        || target_of(upload, 0x23a) != no_view + 32 || target_of(upload, 0x245) != no_view + 48
        || memcmp(target_of(upload, 0x27b), &one, sizeof(one)) != 0)
        return false;

    uint8_t *get_4x4 = target_of(upload, 0x363);
    if (!code_matches(get_4x4, &k_get_4x4))
        return false;
    uint8_t *get_rotation = target_of(get_4x4, 0x20), *set_4x4 = target_of(get_4x4, 0xa7);
    return code_matches(get_rotation, &k_get_rotation) && code_matches(target_of(get_4x4, 0x65), &k_multiply_3x3)
           && code_matches(set_4x4, &k_set_4x4) && holds(target_of(get_4x4, 0x3b), 1, 0, 0, 0)
           && holds(target_of(get_4x4, 0x51), 0, 1, 0, 0) && holds(target_of(get_4x4, 0x4a), 0, 0, 1, 0)
           && holds(target_of(get_rotation, 0x37), 1, 0, 0, 0)
           && holds(target_of(get_rotation, 0x07), 0.0f, -0.0f, -0.0f, -0.0f)
           && holds(target_of(get_rotation, 0x6b), 0.0f, -0.0f, -0.0f, -0.0f)
           && holds(target_of(get_rotation, 0x4f), -0.0f, 0.0f, -0.0f, -0.0f)
           && holds(target_of(set_4x4, 0x15), 1, 1, 1, 1);
}

/* The one vtable slot that holds the function, or NULL if there is none or more than one. */
static uint8_t *find_vtable_slot(const uint8_t *function, uint8_t *rdata_start, uint8_t *rdata_end)
{
    uint8_t *found = NULL;
    for (uint8_t *slot = rdata_start; slot + 8 <= rdata_end; slot += 8) {
        if (*(uint8_t **)slot != function)
            continue;
        if (found)
            return NULL;
        found = slot;
    }
    return found;
}

static int install(uint8_t *upload, uint8_t *rdata_start, uint8_t *rdata_end)
{
    if (g_stats.installed)
        return XP_ERR_STATE;
    if (!upload || !rdata_start || rdata_start >= rdata_end || (uintptr_t)rdata_start % 8 != 0)
        return XP_ERR_ARGS;
    if (!IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE))
        return XP_ERR_CPU;
    if (!code_is_known(upload))
        return XP_ERR_BYTES;
    uint8_t *slot = find_vtable_slot(upload, rdata_start, rdata_end);
    if (!slot)
        return XP_ERR_BYTES;

    g_original = (void *)upload;
    g_render_manager = (void *)target_of(upload, 0x60);
    g_map = (void *)target_of(upload, 0x9a);
    g_d3d_index = (void *)target_of(target_of(upload, 0x9a), 0x37);
    g_rotation_matrix = (void *)target_of(upload, 0x1d8);
    g_multiply = (void *)target_of(upload, 0x21e);
    g_world_without_view = (void *)target_of(upload, 0x227);
    g_identity = (void *)target_of(upload, 0x2f4);
    g_calculate = (void *)target_of(upload, 0x357);
    g_unmap = (void *)target_of(upload, 0x5b8);
    g_vtable_slot = slot;
    int result = swap_qword(slot, (uintptr_t)upload, (uintptr_t)xp_upload_bone_matrices);
    g_stats.installed = result == XP_OK;
    return result;
}

EXPORT int xp_bones_install(void *upload, void *rdata_start, void *rdata_end)
{
    AcquireSRWLockExclusive(&g_lock);
    int result = g_stats.last_error = install(upload, rdata_start, rdata_end);
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT int xp_bones_uninstall(void)
{
    int result = XP_ERR_STATE;
    AcquireSRWLockExclusive(&g_lock);
    if (g_stats.installed) {
        result = swap_qword(g_vtable_slot, (uintptr_t)xp_upload_bone_matrices, (uintptr_t)g_original);
        g_stats.installed = result != XP_OK;
        InterlockedExchange(&g_verify, 0);
    }
    g_stats.last_error = result;
    ReleaseSRWLockExclusive(&g_lock);
    return result;
}

EXPORT void xp_bones_set_verify(int on)
{
    InterlockedExchange(&g_verify, on != 0);
}

EXPORT void xp_bones_get_stats(BoneStats *out)
{
    *out = g_stats;
    out->verify = g_verify;
    out->version = XP_VERSION;
}
