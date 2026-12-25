/* The game's accessBoneModelSpace against the patched one, stale tables, and memory use with many skeletons. */
#include "game.h"

#define ACCESS 0x141f0d3b0
#define MAX_BONES 400
#define CALLS 600

typedef Transform *(*access_fn)(HavokPose *pose, int bone, int propagate);

typedef struct Character {
    HavokPose pose;
    HavokSkeleton skeleton;
    int16_t parents[MAX_BONES];
    uint32_t flags[MAX_BONES];
    _Alignas(16) Transform local[MAX_BONES], model[MAX_BONES];
} Character;

typedef struct Call {
    int bone, propagate;
} Call;

static int (*xp_havok_install)(void *);
static int (*xp_havok_uninstall)(void);
static void (*xp_havok_set_verify)(int);
static void (*xp_new_frame)(void);
static void (*xp_get_stats)(HavokStats *);
static access_fn xp_havok_access_bone_model_space;
static const access_fn game_access = (access_fn)ACCESS;

static int install(void)
{
    return xp_havok_install(GAME(ACCESS));
}

static void connect(Character *character, int bone_count)
{
    character->skeleton.parents = character->parents;
    character->skeleton.parent_count = character->skeleton.bone_count = bone_count;
    HavokPose *pose = &character->pose;
    pose->skeleton = &character->skeleton;
    pose->local = character->local;
    pose->model = character->model;
    pose->flags = character->flags;
    pose->local_count = pose->model_count = pose->flag_count = bone_count;
}

static void randomize_transform(Transform *transform)
{
    float *values = transform->position;
    for (int i = 0; i < 12; i++)
        values[i] = (float)(int32_t)random_u32() / 2147483648.0f;
}

static void make_character(Character *character, int bone_count)
{
    enum { RANDOM_TREE, CHAIN, SEVERAL_ROOTS } shape = random_below(3);
    memset(character, 0, sizeof(*character));
    connect(character, bone_count);
    for (int bone = 0; bone < bone_count; bone++) {
        bool root = bone == 0 || (shape == SEVERAL_ROOTS && one_in(7));
        character->parents[bone] = (int16_t)(root ? -1 : shape == CHAIN ? bone - 1 : (int)random_below(bone));
        randomize_transform(&character->local[bone]);
        character->model[bone] = character->local[bone];
        character->local[bone].position[3] = 0;
    }
    character->pose.model_in_sync = character->pose.local_in_sync = 1;
}

static bool same_state(const Character *a, const Character *b)
{
    return memcmp(a->local, b->local, sizeof(a->local)) == 0 && memcmp(a->model, b->model, sizeof(a->model)) == 0
           && memcmp(a->flags, b->flags, sizeof(a->flags)) == 0 && a->pose.model_in_sync == b->pose.model_in_sync
           && a->pose.local_in_sync == b->pose.local_in_sync;
}

static void test_refuses_changed_code(void)
{
    CHECK_REFUSES_CHANGE(ACCESS + 0x35, install()); /* another branch target */
}

static void test_same_as_game(void)
{
    static Character expected, actual;
    uint8_t code[0x90];
    memcpy(code, GAME(ACCESS), sizeof(code));
    long rounds = 0;
    for (double end = now_us() + 5e6; now_us() < end; rounds++) {
        seed_random((uint32_t)rounds);
        int bone_count = 1 + (int)random_below(MAX_BONES);
        make_character(&expected, bone_count);
        actual = expected;
        connect(&actual, bone_count);

        Call calls[CALLS];
        ptrdiff_t results[CALLS];
        for (int i = 0; i < CALLS; i++) {
            calls[i] = (Call){(int)random_below(bone_count), one_in(12)};
            results[i] = game_access(&expected.pose, calls[i].bone, calls[i].propagate) - expected.model;
        }
        check(install() == XP_OK, "install");
        xp_havok_set_verify(rounds % 4 == 0);
        for (int i = 0; i < CALLS; i++) {
            if (i % 100 == 0)
                xp_new_frame();
            Transform *result = game_access(&actual.pose, calls[i].bone, calls[i].propagate);
            check(result - actual.model == results[i], "another bone returned");
        }
        check(xp_havok_uninstall() == XP_OK, "uninstall");
        check(same_state(&expected, &actual), "another pose than the game's");
    }
    check(memcmp(code, GAME(ACCESS), sizeof(code)) == 0, "the game's bytes were not restored");
    HavokStats stats;
    xp_get_stats(&stats);
    check(stats.verified > 0 && stats.mismatches == 0 && !stats.verify, "verification");
    printf("%ld calls identical, %llu of them verified\n", rounds * CALLS, stats.verified);
}

static void test_stale_table_is_rebuilt(void)
{
    static Character character;
    make_character(&character, 3);
    character.parents[1] = character.parents[2] = 0;
    xp_new_frame();
    xp_havok_access_bone_model_space(&character.pose, 0, 0);

    character.parents[2] = 1;
    xp_havok_set_verify(1);
    xp_havok_access_bone_model_space(&character.pose, 1, 0);
    xp_havok_set_verify(0);
    character.flags[2] = 0;
    xp_havok_access_bone_model_space(&character.pose, 1, 0);
    check(character.flags[2] == LOCAL_DIRTY, "a stale table was used again after a mismatch");
    puts("stale table rebuilt after a mismatch");
}

static void test_retired_tables_are_freed(void)
{
    enum { SKELETONS = 6000, BONES = 40, FRAMES = 6 }; /* more skeletons than the 4,096 slots */
    static struct {
        HavokPose pose;
        HavokSkeleton skeleton;
        int16_t parents[BONES];
        uint32_t flags[BONES];
    } all[SKELETONS];
    static Transform model[BONES];
    for (int i = 0; i < SKELETONS; i++) {
        all[i].skeleton.parents = all[i].parents;
        all[i].skeleton.bone_count = BONES;
        all[i].pose.skeleton = &all[i].skeleton;
        all[i].pose.model = model;
        all[i].pose.flags = all[i].flags;
        for (int bone = 0; bone < BONES; bone++)
            all[i].parents[bone] = (int16_t)(bone ? (int)random_below(bone) : -1);
    }
    for (int i = 0; i < FRAMES * SKELETONS; i++) {
        if (i % SKELETONS == 0)
            xp_new_frame();
        uint32_t *flags = all[i % SKELETONS].flags;
        const int16_t *parents = all[i % SKELETONS].parents;
        for (int bone = 0; bone < BONES; bone += 13) {
            memset(flags, 0, sizeof(all[0].flags));
            xp_havok_access_bone_model_space(&all[i % SKELETONS].pose, bone, 0);
            for (int other = bone + 1; other < BONES; other++)
                check((flags[other] == LOCAL_DIRTY) == (parents[other] == bone), "wrong children");
        }
    }
    HavokStats full, after;
    xp_get_stats(&full);
    for (int frame = 0; frame < 8200; frame++)
        xp_new_frame();
    xp_get_stats(&after);
    check(after.bytes < full.bytes, "retired tables were not freed");
    printf("%d skeletons: %llu evictions, tables %llu KiB, later %llu KiB\n", SKELETONS, after.evictions,
           full.bytes / 1024, after.bytes / 1024);
}

int main(int count, char **arguments)
{
    (void)count;
    set_up(arguments);
    LOAD(xp_havok_install);
    LOAD(xp_havok_uninstall);
    LOAD(xp_havok_set_verify);
    LOAD(xp_new_frame);
    LOAD(xp_get_stats);
    LOAD(xp_havok_access_bone_model_space);

    test_refuses_changed_code();
    test_same_as_game();
    check(install() == XP_OK, "reinstall");
    test_stale_table_is_rebuilt();
    test_retired_tables_are_freed();
    check(xp_havok_uninstall() == XP_OK, "uninstall");
    ExitProcess(0);
}
