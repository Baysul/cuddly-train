/* The game's bone upload task against the replacement, on random model parts. With "bench": times both. */
#include "game.h"

#include <float.h>
#include <math.h>

#define UPLOAD 0x140268b20
#define VTABLE_SLOT 0x14215a050
#define RENDER_MANAGER 0x14290cba0
#define ROTATION_MATRIX_HELPER 0x141f698d0
#define RDATA_START 0x14211a000
#define RDATA_END (RDATA_START + 0x795248)
#define VIEWS 4
#define VIEW_SLOTS 3
#define GUARD_BYTES 64

typedef void (*upload_fn)(ModelPart *part);

typedef struct Matrix3x4 {
    float values[12];
} Matrix3x4;

static int (*xp_bones_install)(void *, void *, void *);
static int (*xp_bones_uninstall)(void);
static void (*xp_bones_set_verify)(int);
static void (*xp_bones_get_stats)(BoneStats *);
static upload_fn xp_upload_bone_matrices;
static const upload_fn game_upload = (upload_fn)UPLOAD;

static uint8_t *g_manager;
static float g_cameras[VIEWS * VIEW_SLOTS][24];

static int install(void)
{
    return xp_bones_install(GAME(UPLOAD), GAME(RDATA_START), GAME(RDATA_END));
}

/* ---- Random input ---- */

static enum { PLAUSIBLE, WITH_SPECIAL_VALUES, ANY_BITS } g_values;

static float random_float(float scale)
{
    static const float special[] = {0.0f, -0.0f, 1.0f, -1.0f, 1e-42f, -1e-42f, 1e30f, -1e-30f, FLT_MAX, FLT_MIN};
    if (g_values == ANY_BITS && one_in(8)) {
        uint32_t bits = random_u32();
        float value;
        memcpy(&value, &bits, sizeof(value));
        return value;
    }
    if (g_values != PLAUSIBLE && one_in(6))
        return special[random_below(ARRAYSIZE(special))];
    return (float)(int32_t)random_u32() / 2147483648.0f * scale;
}

static void fill_random(float *values, size_t count, float scale)
{
    for (size_t i = 0; i < count; i++)
        values[i] = random_float(scale);
}

static void random_transform(Transform *transform, float distance)
{
    fill_random(transform->position, 4, distance);
    fill_random(transform->rotation, 4, 1);
    fill_random(transform->scale, 4, 2);
    if (g_values != PLAUSIBLE)
        return;
    float *q = transform->rotation, length = 0;
    for (int i = 0; i < 4; i++)
        length += q[i] * q[i];
    for (int i = 0; i < 4; i++)
        q[i] /= sqrtf(length + 1e-9f);
}

static void *allocate(size_t bytes)
{
    void *memory = _aligned_malloc(bytes + GUARD_BYTES, 64);
    memset(memory, 0, bytes + GUARD_BYTES);
    return memory;
}

static HavokPose *random_pose(int bone_count, bool dirty)
{
    HavokPose *pose = allocate(sizeof(*pose));
    HavokSkeleton *skeleton = allocate(sizeof(*skeleton));
    int16_t *parents = allocate(bone_count * sizeof(*parents));
    pose->skeleton = skeleton;
    pose->local = allocate(bone_count * sizeof(Transform));
    pose->model = allocate(bone_count * sizeof(Transform));
    pose->flags = allocate(bone_count * sizeof(uint32_t));
    pose->local_count = pose->model_count = pose->flag_count = bone_count;
    pose->local_in_sync = 1;
    skeleton->parents = parents;
    skeleton->parent_count = skeleton->bone_count = bone_count;
    for (int bone = 0; bone < bone_count; bone++) {
        parents[bone] = (int16_t)(bone ? (int)random_below(bone) : -1);
        random_transform(&pose->local[bone], 2);
        random_transform(&pose->model[bone], 2);
        pose->flags[bone] = dirty && bone > 0 && one_in(4) ? MODEL_DIRTY : 0;
    }
    return pose;
}

static void free_pose(HavokPose *pose)
{
    if (!pose)
        return;
    _aligned_free((void *)pose->skeleton->parents);
    _aligned_free((void *)pose->skeleton);
    _aligned_free(pose->local);
    _aligned_free(pose->model);
    _aligned_free(pose->flags);
    _aligned_free(pose);
}

static Skeleton *random_skeleton(int partial_count, int bone_count, bool missing_poses, bool dirty)
{
    Skeleton *skeleton = allocate(sizeof(*skeleton));
    PartialSkeleton *partials = allocate(partial_count * sizeof(*partials));
    for (int i = 0; i < partial_count; i++)
        partials[i].pose = missing_poses && one_in(5) ? NULL : random_pose(bone_count, dirty);
    random_transform(&skeleton->transform, 50);
    skeleton->partials = partials;
    skeleton->partial_count = (uint16_t)partial_count;
    return skeleton;
}

static void free_skeleton(Skeleton *skeleton)
{
    for (int i = 0; i < skeleton->partial_count; i++)
        free_pose(skeleton->partials[i].pose);
    _aligned_free((void *)skeleton->partials);
    _aligned_free(skeleton);
}

static Buffer *dynamic_buffer(size_t bone_count)
{
    static uint8_t d3d_buffer;
    Buffer *buffer = allocate(sizeof(*buffer));
    buffer->size = (uint32_t)(bone_count * sizeof(Matrix3x4));
    buffer->flags = 0x10;
    buffer->d3d_buffers[0] = buffer->d3d_buffers[1] = &d3d_buffer;
    buffer->mapped = allocate(buffer->size);
    return buffer;
}

static ModelPart *random_part(const Skeleton *skeleton, int skeleton_bones, uint32_t bone_count, bool refresh)
{
    ModelPart *part = allocate(sizeof(*part));
    uint16_t *bones = allocate(bone_count * sizeof(*bones));
    float *inverse_binds = allocate(bone_count * sizeof(Matrix3x4));
    for (uint32_t i = 0; i < bone_count; i++)
        bones[i] = (uint16_t)(random_below(skeleton->partial_count) << 12 | random_below(skeleton_bones));
    fill_random(inverse_binds, bone_count * 12, 1);
    random_transform(&part->transform, 50);
    part->partials = skeleton->partials;
    part->buffers[0] = part->buffers[1] = dynamic_buffer(bone_count);
    part->view = (uint16_t)random_below(VIEWS);
    part->view_slot = (uint16_t)random_below(VIEW_SLOTS);
    part->bones = bones;
    part->inverse_binds = inverse_binds;
    part->bone_count = bone_count;
    part->changed = (uint8_t)random_u32();
    part->previously_changed = (uint8_t)random_u32();
    part->skeleton = refresh ? skeleton : NULL;
    return part;
}

static void free_part(ModelPart *part)
{
    Buffer *buffer = part->buffers[0] ? part->buffers[0] : part->buffers[1];
    _aligned_free(buffer->mapped);
    _aligned_free(buffer);
    _aligned_free((void *)part->bones);
    _aligned_free((void *)part->inverse_binds);
    _aligned_free(part);
}

static void randomize_views(void)
{
    fill_random(g_cameras[0], ARRAYSIZE(g_cameras) * ARRAYSIZE(g_cameras[0]), 3);
    for (int view = 0; view < VIEWS; view++)
        for (int slot = 0; slot < VIEW_SLOTS; slot++)
            ((View *)g_manager)[view].slots[slot].camera =
                one_in(6) ? NULL : (uint8_t *)g_cameras[view * VIEW_SLOTS + slot];
    g_manager[MANAGER_FRAME_PARITY] = (uint8_t)random_below(2);
}

/* ---- Comparison ---- */

/* Everything the upload may change: the part, its output, and the poses it brings up to date. */
typedef struct Result {
    ModelPart part;
    float output[80 * 12 + GUARD_BYTES / sizeof(float)];
    struct {
        Transform local[120], model[120];
        uint32_t flags[120];
        uint8_t in_sync[2];
    } poses[5];
} Result;

static void copy_poses(Result *result, const Skeleton *skeleton, bool restore)
{
    for (int i = 0; i < skeleton->partial_count; i++) {
        HavokPose *pose = skeleton->partials[i].pose;
        if (!pose)
            continue;
        void *saved[] = {result->poses[i].local, result->poses[i].model, result->poses[i].flags,
                         result->poses[i].in_sync};
        void *live[] = {pose->local, pose->model, pose->flags, &pose->model_in_sync};
        size_t transforms = pose->model_count * sizeof(Transform);
        size_t bytes[] = {transforms, transforms, pose->flag_count * sizeof(uint32_t), 2};
        for (int k = 0; k < 4; k++)
            memcpy(restore ? live[k] : saved[k], restore ? saved[k] : live[k], bytes[k]);
    }
}

static void run(upload_fn upload, ModelPart *part, const Skeleton *skeleton, Result *result)
{
    Buffer *buffer = part->buffers[g_manager[MANAGER_FRAME_PARITY]];
    size_t bytes = part->bone_count * sizeof(Matrix3x4) + GUARD_BYTES;
    memset(result, 0, sizeof(*result));
    if (buffer)
        memset(buffer->mapped, 0xcd, bytes);
    upload(part);
    result->part = *part;
    if (buffer)
        memcpy(result->output, buffer->mapped, bytes);
    copy_poses(result, skeleton, false);
}

static bool same_outputs(const Result *a, const Result *b)
{
    for (size_t i = 0; i < ARRAYSIZE(a->output); i++)
        if (memcmp(&a->output[i], &b->output[i], sizeof(float)) != 0 && !(isnan(a->output[i]) && isnan(b->output[i])))
            return false;
    return memcmp(&a->part, &b->part, sizeof(a->part)) == 0 && memcmp(a->poses, b->poses, sizeof(a->poses)) == 0;
}

/* ---- Tests ---- */

static void test_install(void)
{
    void **slot = GAME(VTABLE_SLOT);
    CHECK_REFUSES_CHANGE(UPLOAD + 0x400, install());
    CHECK_REFUSES_CHANGE(ROTATION_MATRIX_HELPER + 9, install());
    check(install() == XP_OK && *slot == (void *)xp_upload_bone_matrices, "install");
    check(install() == XP_ERR_STATE, "installed twice");
    check(xp_bones_uninstall() == XP_OK && *slot == (void *)game_upload, "uninstall");
    check(install() == XP_OK, "reinstall");
    puts("install, refusals, uninstall, reinstall");
}

static void test_same_as_game(void)
{
    static Result before, expected, actual;
    long parts = 0, bones = 0;
    for (double end = now_us() + 6e6; now_us() < end; parts++) {
        g_values = parts % 3;
        int skeleton_bones = 1 + (int)random_below(120);
        uint32_t bone_count = parts % 50 == 0 ? 0 : 1 + random_below(80);
        bool dirty = parts % 2;
        Skeleton *skeleton = random_skeleton(1 + (int)random_below(5), skeleton_bones, true, dirty);
        ModelPart *part = random_part(skeleton, skeleton_bones, bone_count, one_in(2));
        randomize_views();
        int parity = g_manager[MANAGER_FRAME_PARITY];
        if (parts % 40 == 3) /* the map fails */
            memset(part->buffers[parity]->d3d_buffers, 0, sizeof(part->buffers[parity]->d3d_buffers));
        if (parts % 40 == 1)
            part->buffers[parity] = NULL;

        ModelPart original_part = *part;
        copy_poses(&before, skeleton, false);
        run(game_upload, part, skeleton, &expected);
        *part = original_part;
        copy_poses(&before, skeleton, true);
        run(xp_upload_bone_matrices, part, skeleton, &actual);
        check(same_outputs(&expected, &actual), "another result than the game's");

        bones += bone_count;
        free_part(part);
        free_skeleton(skeleton);
    }
    printf("%ld parts, %ld bones: identical\n", parts, bones);
}

static void test_verify_mode(void)
{
    enum { PARTS = 1000, BONES = 64 };
    g_values = PLAUSIBLE;
    g_manager[MANAGER_FRAME_PARITY] = 0;
    Skeleton *skeleton = random_skeleton(3, 100, false, true);
    BoneStats stats;
    xp_bones_set_verify(1);
    for (int i = 0; i < PARTS; i++)
        xp_upload_bone_matrices(random_part(skeleton, 100, BONES, true));
    xp_bones_get_stats(&stats);
    check(stats.verified == PARTS && stats.bones == PARTS * BONES && stats.mismatches == 0, "verification");

    for (int i = 0; i < PARTS; i++) {
        ModelPart *part = random_part(skeleton, 100, BONES, true);
        memset(part->buffers[0]->d3d_buffers, 0, sizeof(part->buffers[0]->d3d_buffers));
        memset(part->buffers[0]->mapped, 0xcd, part->buffers[0]->size);
        xp_upload_bone_matrices(part);
    }
    xp_bones_get_stats(&stats);
    check(stats.verified == PARTS && stats.mismatches == 0, "compared a buffer that was never mapped");
    xp_bones_set_verify(0);
    printf("verify mode: %d parts agree, failed maps skipped\n", PARTS);
}

/* ---- Benchmark ---- */

static double ns_per_bone(upload_fn upload, ModelPart **parts, int part_count, int repeats, uint32_t bones)
{
    double start = now_us();
    for (int repeat = 0; repeat < repeats; repeat++)
        for (int i = 0; i < part_count; i++)
            upload(parts[i]);
    return (now_us() - start) * 1000 / ((double)repeats * part_count * bones);
}

static void benchmark(void)
{
    enum { CHARACTERS = 200, PARTS = 10, BONES = 60 };
    static ModelPart *parts[CHARACTERS * PARTS];
    g_values = PLAUSIBLE;
    for (int i = 0; i < CHARACTERS * PARTS; i++) {
        static Skeleton *skeleton;
        if (i % PARTS == 0)
            skeleton = random_skeleton(4, 120, false, false);
        parts[i] = random_part(skeleton, 120, BONES, true);
    }
    double many[2] = {DBL_MAX, DBL_MAX}, one[2] = {DBL_MAX, DBL_MAX};
    for (int round = 0; round < 60; round++) {
        for (int ours = 0; ours < 2; ours++) {
            upload_fn upload = ours ? xp_upload_bone_matrices : game_upload;
            double many_ns = ns_per_bone(upload, parts, CHARACTERS * PARTS, 1, BONES);
            double one_ns = ns_per_bone(upload, parts, 1, 300, BONES);
            many[ours] = min(many[ours], many_ns);
            one[ours] = min(one[ours], one_ns);
        }
    }
    printf("ns per bone, 2,000 parts: game %.1f, replacement %.1f (%.1fx)\n", many[0], many[1], many[0] / many[1]);
    printf("ns per bone, one part:    game %.1f, replacement %.1f (%.1fx)\n", one[0], one[1], one[0] / one[1]);
}

int main(int count, char **arguments)
{
    set_up(arguments);
    LOAD(xp_bones_install);
    LOAD(xp_bones_uninstall);
    LOAD(xp_bones_set_verify);
    LOAD(xp_bones_get_stats);
    LOAD(xp_upload_bone_matrices);
    seed_random(GetTickCount());
    g_manager = allocate(MANAGER_FRAME_PARITY + 1);
    *(uint8_t **)GAME(RENDER_MANAGER) = g_manager;

    test_install();
    if (count > 3 && strcmp(arguments[3], "bench") == 0) {
        benchmark();
    } else {
        test_same_as_game();
        test_verify_mode();
    }
    ExitProcess(0);
}
