/*
 * Builds the joint left + right LR oblique table for 6x6x6 phase 2.
 *
 *   build-666-lr-oblique-pair --output FILE [--threads N] [--max-depth D]
 *   build-666-lr-oblique-pair --verify FILE [--samples N] [--seed S]
 *
 * Geometry, symmetry reduction and cell indexing live in lr_oblique_pair_666.h
 * in the solver repo; the searcher includes the same header.
 *
 * The build is a level-synchronous breadth-first search over one byte per cell
 * (depth + 1, 0 = unseen) in anonymous memory, one row per left-oblique class.
 * Every write also goes to the state's other cells (stabilizer images and the
 * mirrored view when the two classes tie), so every cell that stands for the
 * same state holds the same value.
 *
 * Output is a header plus two bits per cell (depth % 3 + 1, 0 = unseen) in a
 * sparse file. --max-depth D stops after D plies; the header then tells the
 * searcher that an unseen cell is at least D + 1 away. It is for tests.
 *
 * --verify checks a finished file without the breadth-first search: every raw
 * state within VERIFY_BFS_DEPTH plies reads its exact depth, every cell of a
 * sampled state holds the same value, and walking a sampled state down to the
 * goal never gets stuck and is no longer than the scramble that made it.
 */
#include "../../rubiks-cube-NxNxN-solver/rubikscubennnsolver/lr_oblique_pair_666.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_THREADS 128
#define PACK_CHUNK_BYTES (UINT64_C(1) << 20)
#define STATE_CELLS (2 * LOP_ROTATIONS)
#define VERIFY_BFS_DEPTH 5

static uint8_t *cells;
static uint32_t *row_flags;     /* bit v set when the row holds a cell of value v */
static uint32_t *mask_at_order; /* order position -> right mask */
static uint64_t level_cells[LOP_MAX_DEPTH + 2];

struct level_job {
    uint32_t *rows;
    uint32_t row_count;
    unsigned int value;
    int expand;
    atomic_uint_fast32_t next;
    atomic_uint_fast64_t total;
};

static double seconds_since(const struct timeval *start)
{
    struct timeval now;

    gettimeofday(&now, NULL);
    return (double)(now.tv_sec - start->tv_sec) + (double)(now.tv_usec - start->tv_usec) / 1e6;
}

static void init_mask_at_order(void)
{
    mask_at_order = malloc((size_t)LOP_UNIVERSE * sizeof(*mask_at_order));
    if (!mask_at_order) {
        lop_fail("out of memory");
    }
    for (uint32_t rank = 0; rank < LOP_UNIVERSE; rank++) {
        mask_at_order[lop.order[rank]] = lop_unrank(rank);
    }
}

static inline unsigned int view_cells(
    uint32_t class_id,
    unsigned int rotation,
    uint32_t second,
    uint64_t out[STATE_CELLS],
    uint32_t rows[STATE_CELLS],
    unsigned int count
)
{
    uint64_t base = lop.row_offset[class_id] - lop.row_start[class_id];

    for (unsigned int index = 0; index < lop.stab_count[class_id]; index++) {
        unsigned int combined = lop.compose[lop.stab[class_id][index]][rotation];

        out[count] = base + lop.order[lop_rank(lop_rotate(combined, 1, second))];
        rows[count++] = class_id;
    }
    return count;
}

/*
 * Every cell of a state. left_entry is lop.class_of of the left mask and
 * left_mirror its mirror image, which a caller can share across many right masks.
 */
static inline unsigned int state_cells(
    uint32_t left_entry,
    uint32_t left_mirror,
    uint32_t right,
    uint64_t out[STATE_CELLS],
    uint32_t rows[STATE_CELLS]
)
{
    uint32_t mirror_entry = lop.mirror_class_of[lop_rank(right)];
    uint32_t left_class = left_entry >> 3;
    uint32_t mirror_class = mirror_entry >> 3;
    unsigned int count = 0;

    if (left_class <= mirror_class) {
        count = view_cells(left_class, left_entry & 7, right, out, rows, count);
    }
    if (mirror_class <= left_class) {
        count = view_cells(mirror_class, mirror_entry & 7, left_mirror, out, rows, count);
    }
    return count;
}

static inline void write_state(uint32_t left_entry, uint32_t left_mirror, uint32_t right, uint8_t value)
{
    uint64_t out[STATE_CELLS];
    uint32_t rows[STATE_CELLS];
    unsigned int count = state_cells(left_entry, left_mirror, right, out, rows);

    for (unsigned int index = 0; index < count; index++) {
        if (__atomic_load_n(&cells[out[index]], __ATOMIC_RELAXED) == 0) {
            __atomic_store_n(&cells[out[index]], value, __ATOMIC_RELAXED);
            if (!(__atomic_load_n(&row_flags[rows[index]], __ATOMIC_RELAXED) & (UINT32_C(1) << value))) {
                __atomic_fetch_or(&row_flags[rows[index]], UINT32_C(1) << value, __ATOMIC_RELAXED);
            }
        }
    }
}

/* Order positions of every cell equal to value in a row. Racing writers only store value + 1. */
static size_t collect_frontier(uint32_t class_id, uint8_t value, uint32_t *out)
{
    const uint8_t *row = cells + lop.row_offset[class_id];
    size_t length = LOP_UNIVERSE - lop.row_start[class_id];
    uint32_t first = lop.row_start[class_id];
    const uint64_t pattern = UINT64_C(0x0101010101010101) * value;
    size_t count = 0;
    size_t index = 0;

    for (; index + 8 <= length; index += 8) {
        uint64_t word;
        uint64_t difference;

        memcpy(&word, row + index, 8);
        difference = word ^ pattern;
        if ((difference - UINT64_C(0x0101010101010101)) & ~difference & UINT64_C(0x8080808080808080)) {
            for (unsigned int lane = 0; lane < 8; lane++) {
                if (row[index + lane] == value) {
                    out[count++] = mask_at_order[first + index + lane];
                }
            }
        }
    }
    for (; index < length; index++) {
        if (row[index] == value) {
            out[count++] = mask_at_order[first + index];
        }
    }
    return count;
}

static void expand_row(uint32_t class_id, const uint32_t *frontier, size_t count, uint8_t value)
{
    uint32_t representative = lop.rep_mask[class_id];
    uint8_t next = (uint8_t)(value + 1);

    for (unsigned int move = 0; move < LOP_MOVES; move++) {
        uint32_t left = lop_move(0, move, representative);
        uint32_t left_entry = lop.class_of[lop_rank(left)];
        uint32_t left_mirror = lop_mirror(0, left);

        for (size_t index = 0; index < count; index++) {
            write_state(left_entry, left_mirror, lop_move(1, move, frontier[index]), next);
        }
    }
}

static void *level_worker(void *argument)
{
    struct level_job *job = argument;
    uint32_t *frontier = malloc((size_t)LOP_UNIVERSE * sizeof(*frontier));
    uint64_t local = 0;

    if (!frontier) {
        lop_fail("out of memory");
    }
    for (;;) {
        uint32_t position = (uint32_t)atomic_fetch_add(&job->next, 1);
        uint32_t class_id;
        size_t count;

        if (position >= job->row_count) {
            break;
        }
        class_id = job->rows[position];
        count = collect_frontier(class_id, (uint8_t)job->value, frontier);
        local += count;
        if (job->expand && count) {
            expand_row(class_id, frontier, count, (uint8_t)job->value);
        }
    }
    atomic_fetch_add(&job->total, local);
    free(frontier);
    return NULL;
}

static void run_threads(void *(*routine)(void *), void *argument, unsigned int threads)
{
    pthread_t handles[MAX_THREADS];

    for (unsigned int index = 0; index < threads; index++) {
        if (pthread_create(&handles[index], NULL, routine, argument)) {
            lop_fail("could not start a thread");
        }
    }
    for (unsigned int index = 0; index < threads; index++) {
        pthread_join(handles[index], NULL);
    }
}

/* Row holding cell, by binary search over lop.row_offset. */
static uint32_t row_of_cell(uint64_t cell)
{
    uint32_t low = 0;
    uint32_t high = lop.classes - 1;

    while (low < high) {
        uint32_t middle = low + (high - low + 1) / 2;

        if (lop.row_offset[middle] <= cell) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    return low;
}

struct pack_job {
    int fd;
    uint64_t bytes;
    uint64_t chunks;
    atomic_uint_fast64_t next;
};

static void *pack_worker(void *argument)
{
    struct pack_job *job = argument;
    unsigned char *buffer = malloc(PACK_CHUNK_BYTES);

    if (!buffer) {
        lop_fail("out of memory");
    }
    for (;;) {
        uint64_t chunk = atomic_fetch_add(&job->next, 1);
        uint64_t first_byte;
        uint64_t length;
        uint64_t first_cell;
        uint64_t last_cell;
        uint32_t last_row;
        int any = 0;

        if (chunk >= job->chunks) {
            break;
        }
        first_byte = chunk * PACK_CHUNK_BYTES;
        length = job->bytes - first_byte < PACK_CHUNK_BYTES ? job->bytes - first_byte : PACK_CHUNK_BYTES;
        first_cell = first_byte * 4;
        last_cell = first_cell + length * 4 - 1;
        if (last_cell >= lop.cells) {
            last_cell = lop.cells - 1;
        }
        last_row = row_of_cell(last_cell);
        for (uint32_t row = row_of_cell(first_cell); row <= last_row && !any; row++) {
            any = row_flags[row] != 0;
        }
        if (!any) {
            continue; /* leaves a hole in the sparse file */
        }
        for (uint64_t index = 0; index < length; index++) {
            unsigned char packed = 0;

            for (unsigned int lane = 0; lane < 4; lane++) {
                uint64_t cell = (first_byte + index) * 4 + lane;
                unsigned int value = cell < lop.cells ? cells[cell] : 0;

                packed |= (unsigned char)((value ? (value - 1) % 3 + 1 : 0) << (2 * lane));
            }
            buffer[index] = packed;
        }
        if (pwrite(job->fd, buffer, length, (off_t)(LOP_HEADER_BYTES + first_byte)) != (ssize_t)length) {
            lop_fail("write failed");
        }
    }
    free(buffer);
    return NULL;
}

static int build(const char *output, unsigned int threads, unsigned int max_depth, int limited)
{
    struct timeval start;
    struct lop_header header;
    uint32_t *rows = malloc((size_t)lop.classes * sizeof(*rows));
    uint64_t seen = 0;
    unsigned int deepest = 0;
    unsigned int any_flags = 0;

    gettimeofday(&start, NULL);
    printf("%u left-oblique classes, %" PRIu64 " cells\n", lop.classes, lop.cells);
    fflush(stdout);
    cells = mmap(NULL, lop.cells, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (cells == MAP_FAILED) {
        fprintf(stderr, "ERROR: could not map %" PRIu64 " bytes: %s\n", lop.cells, strerror(errno));
        return 1;
    }
    /* Writes land anywhere in 34 GB; 4 KB pages would make nearly every one a TLB miss. */
    madvise(cells, lop.cells, MADV_HUGEPAGE);
    row_flags = calloc(lop.classes, sizeof(*row_flags));
    if (!row_flags || !rows) {
        lop_fail("out of memory");
    }
    init_mask_at_order();
    write_state(lop.class_of[lop_rank(LOP_GOAL_MASK)], lop_mirror(0, LOP_GOAL_MASK), LOP_GOAL_MASK, 1);

    for (unsigned int value = 1; value <= LOP_MAX_DEPTH + 1; value++) {
        struct level_job job;
        uint32_t row_count = 0;

        for (uint32_t row = 0; row < lop.classes; row++) {
            if (row_flags[row] & (UINT32_C(1) << value)) {
                rows[row_count++] = row;
            }
        }
        if (!row_count) {
            break;
        }
        job.rows = rows;
        job.row_count = row_count;
        job.value = value;
        job.expand = (!limited || value - 1 < max_depth) && value <= LOP_MAX_DEPTH;
        atomic_init(&job.next, 0);
        atomic_init(&job.total, 0);
        run_threads(level_worker, &job, threads);
        level_cells[value] = (uint64_t)atomic_load(&job.total);
        seen += level_cells[value];
        deepest = value - 1;
        printf(
            "depth %u: %" PRIu64 " cells in %u rows (%.1fs)\n", deepest, level_cells[value], row_count,
            seconds_since(&start)
        );
        fflush(stdout);
        if (!job.expand) {
            break;
        }
    }
    for (uint32_t row = 0; row < lop.classes; row++) {
        any_flags |= row_flags[row];
    }
    if (any_flags >> (LOP_MAX_DEPTH + 1)) {
        fprintf(stderr, "ERROR: search reached the %u-ply limit\n", LOP_MAX_DEPTH);
        return 1;
    }
    if (!limited && seen != lop.cells) {
        fprintf(stderr, "ERROR: %" PRIu64 " of %" PRIu64 " cells were never reached\n", lop.cells - seen, lop.cells);
        return 1;
    }
    printf("%" PRIu64 " of %" PRIu64 " cells reached, deepest %u\n", seen, lop.cells, deepest);

    memset(&header, 0, sizeof(header));
    memcpy(header.magic, LOP_MAGIC, sizeof(LOP_MAGIC));
    header.classes = lop.classes;
    header.cells = lop.cells;
    header.deepest = deepest;
    header.partial = limited && seen != lop.cells;
    header.unseen_cost = header.partial ? max_depth + 1 : deepest + 1;
    for (unsigned int depth = 0; depth <= deepest; depth++) {
        header.depth_count[depth] = level_cells[depth + 1];
    }
    {
        char temporary[4096];
        struct pack_job pack;
        int fd;

        snprintf(temporary, sizeof(temporary), "%s.tmp", output);
        fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || ftruncate(fd, (off_t)lop_packed_bytes())) {
            fprintf(stderr, "ERROR: could not create %s: %s\n", temporary, strerror(errno));
            return 1;
        }
        if (pwrite(fd, &header, sizeof(header), 0) != (ssize_t)sizeof(header)) {
            lop_fail("write failed");
        }
        pack.fd = fd;
        pack.bytes = lop_packed_bytes() - LOP_HEADER_BYTES;
        pack.chunks = (pack.bytes + PACK_CHUNK_BYTES - 1) / PACK_CHUNK_BYTES;
        atomic_init(&pack.next, 0);
        run_threads(pack_worker, &pack, threads);
        if (fsync(fd) || close(fd) || rename(temporary, output)) {
            fprintf(stderr, "ERROR: could not finish %s: %s\n", output, strerror(errno));
            return 1;
        }
        printf("wrote %s (%" PRIu64 " bytes) after %.1fs\n", output, lop_packed_bytes(), seconds_since(&start));
    }
    return 0;
}

static uint64_t rng_state = UINT64_C(88172645463325252);

static uint64_t next_random(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

struct verify_totals {
    uint64_t checked;
    uint64_t unseen_skipped;
    uint64_t failures;
};

static void verify_failure(struct verify_totals *totals, const char *what, uint32_t left, uint32_t right, unsigned int value)
{
    if (totals->failures < 20) {
        printf("FAIL %s: left=%06x right=%06x value=%u\n", what, left, right, value);
    }
    totals->failures++;
}

/* expected is the exact depth, or UINT_MAX when only walk_length bounds it. */
static void verify_state(
    const unsigned char *data,
    const struct lop_header *header,
    uint32_t left,
    uint32_t right,
    unsigned int walk_length,
    unsigned int expected,
    struct verify_totals *totals
)
{
    uint64_t out[STATE_CELLS];
    uint32_t rows[STATE_CELLS];
    unsigned int count = state_cells(lop.class_of[lop_rank(left)], lop_mirror(0, left), right, out, rows);
    unsigned int value = lop_value(data, lop_cell(left, right));
    unsigned int depth;
    unsigned int rotation = (unsigned int)(next_random() % LOP_ROTATIONS);
    uint32_t image_left = lop_rotate(rotation, 0, left);
    uint32_t image_right = lop_rotate(rotation, 1, right);

    for (unsigned int index = 0; index < count; index++) {
        if (lop_value(data, out[index]) != value) {
            verify_failure(totals, "cells of one state differ", left, right, value);
            return;
        }
    }
    if (next_random() & 1) {
        uint32_t swapped = lop_mirror(1, image_right);

        image_right = lop_mirror(0, image_left);
        image_left = swapped;
    }
    if (lop_value(data, lop_cell(image_left, image_right)) != value) {
        verify_failure(totals, "symmetry image differs", left, right, value);
        return;
    }
    if (!value) {
        if (!header->partial || walk_length < header->unseen_cost) {
            verify_failure(totals, "unexpected unseen cell", left, right, value);
        } else {
            totals->unseen_skipped++;
        }
        return;
    }
    totals->checked++;
    depth = lop_depth(data, left, right, header->unseen_cost);
    if (depth == UINT8_MAX) {
        verify_failure(totals, "walk to the goal got stuck", left, right, value);
    } else if (depth > walk_length) {
        verify_failure(totals, "depth above the scramble length", left, right, value);
    } else if (expected != UINT32_MAX && depth != expected) {
        verify_failure(totals, "depth differs from breadth-first search", left, right, value);
    }
}

/* Open-addressed set of raw (left, right) states, for the exhaustive shallow check. */
struct state_set {
    uint64_t *slots;
    uint64_t mask;
    uint64_t count;
};

static int state_set_insert(struct state_set *set, uint64_t key)
{
    uint64_t index = ((key * UINT64_C(0x9E3779B97F4A7C15)) >> 20) & set->mask;

    while (set->slots[index]) {
        if (set->slots[index] == key) {
            return 0;
        }
        index = (index + 1) & set->mask;
    }
    if (++set->count > set->mask / 4 * 3) {
        lop_fail("the shallow breadth-first check outgrew its state set");
    }
    set->slots[index] = key;
    return 1;
}

static void verify_shallow(const unsigned char *data, const struct lop_header *header, struct verify_totals *totals)
{
    unsigned int limit = header->partial && header->unseen_cost - 1 < VERIFY_BFS_DEPTH ? header->unseen_cost - 1
                                                                                        : VERIFY_BFS_DEPTH;
    struct state_set set;
    uint64_t *level = malloc(sizeof(uint64_t));
    uint64_t level_count = 1;

    set.mask = (UINT64_C(1) << 26) - 1;
    set.count = 0;
    set.slots = calloc(set.mask + 1, sizeof(uint64_t));
    if (!set.slots || !level) {
        lop_fail("out of memory");
    }
    level[0] = ((uint64_t)LOP_GOAL_MASK << 24) | LOP_GOAL_MASK;
    state_set_insert(&set, level[0]);
    for (unsigned int depth = 0;; depth++) {
        uint64_t *next = NULL;
        uint64_t next_count = 0;

        for (uint64_t index = 0; index < level_count; index++) {
            verify_state(data, header, (uint32_t)(level[index] >> 24), (uint32_t)(level[index] & 0xffffff), depth, depth, totals);
        }
        printf("depth %u: %" PRIu64 " raw states checked\n", depth, level_count);
        fflush(stdout);
        if (depth == limit) {
            break;
        }
        next = malloc(level_count * LOP_MOVES * sizeof(*next));
        if (!next) {
            lop_fail("out of memory");
        }
        for (uint64_t index = 0; index < level_count; index++) {
            uint32_t left = (uint32_t)(level[index] >> 24);
            uint32_t right = (uint32_t)(level[index] & 0xffffff);

            for (unsigned int move = 0; move < LOP_MOVES; move++) {
                uint64_t key = ((uint64_t)lop_move(0, move, left) << 24) | lop_move(1, move, right);

                if (state_set_insert(&set, key)) {
                    next[next_count++] = key;
                }
            }
        }
        free(level);
        level = next;
        level_count = next_count;
    }
    free(level);
    free(set.slots);
}

static int verify(const char *path, uint64_t samples)
{
    struct stat info;
    int fd = open(path, O_RDONLY);
    const unsigned char *mapped;
    const unsigned char *data;
    struct lop_header header;
    struct verify_totals totals = {0, 0, 0};

    if (fd < 0 || fstat(fd, &info)) {
        fprintf(stderr, "ERROR: could not open %s: %s\n", path, strerror(errno));
        return 1;
    }
    if ((uint64_t)info.st_size != lop_packed_bytes()) {
        fprintf(stderr, "ERROR: %s is %" PRIu64 " bytes, expected %" PRIu64 "\n", path, (uint64_t)info.st_size, lop_packed_bytes());
        return 1;
    }
    mapped = mmap(NULL, (size_t)info.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "ERROR: could not map %s: %s\n", path, strerror(errno));
        return 1;
    }
    memcpy(&header, mapped, sizeof(header));
    if (memcmp(header.magic, LOP_MAGIC, sizeof(LOP_MAGIC)) || header.classes != lop.classes || header.cells != lop.cells) {
        fprintf(stderr, "ERROR: %s is not a 6x6x6 LR oblique pair table for this geometry\n", path);
        return 1;
    }
    data = mapped + LOP_HEADER_BYTES;
    printf(
        "%s table, deepest %u, unseen cost %u\n", header.partial ? "partial" : "complete", header.deepest,
        header.unseen_cost
    );
    {
        unsigned int goal = lop_value(data, lop_cell(LOP_GOAL_MASK, LOP_GOAL_MASK));

        printf("goal cell value %u (expect 1)\n", goal);
        if (goal != 1) {
            totals.failures++;
        }
    }
    verify_shallow(data, &header, &totals);
    for (uint64_t sample = 0; sample < samples; sample++) {
        uint32_t left = LOP_GOAL_MASK;
        uint32_t right = LOP_GOAL_MASK;

        if (next_random() & 1) {
            unsigned int length = (unsigned int)(next_random() % (header.partial ? header.unseen_cost + 2 : 25));

            for (unsigned int step = 0; step < length; step++) {
                unsigned int move = (unsigned int)(next_random() % LOP_MOVES);

                left = lop_move(0, move, left);
                right = lop_move(1, move, right);
            }
            verify_state(data, &header, left, right, length, UINT32_MAX, &totals);
        } else {
            left = lop_unrank((uint32_t)(next_random() % LOP_UNIVERSE));
            right = lop_unrank((uint32_t)(next_random() % LOP_UNIVERSE));
            verify_state(data, &header, left, right, UINT32_MAX, UINT32_MAX, &totals);
        }
    }
    printf(
        "verified %" PRIu64 " states, %" PRIu64 " unseen skipped, %" PRIu64 " failures\n", totals.checked,
        totals.unseen_skipped, totals.failures
    );
    return totals.failures ? 1 : 0;
}

static void usage(const char *program)
{
    fprintf(
        stderr,
        "usage: %s --output FILE [--threads N] [--max-depth D]\n       %s --verify FILE [--samples N] [--seed S]\n",
        program, program
    );
}

int main(int argc, char **argv)
{
    const char *output = NULL;
    const char *verify_path = NULL;
    unsigned int threads = (unsigned int)sysconf(_SC_NPROCESSORS_ONLN);
    unsigned int max_depth = 0;
    int limited = 0;
    uint64_t samples = 100000;

    for (int index = 1; index < argc; index++) {
        if (!strcmp(argv[index], "--output") && index + 1 < argc) {
            output = argv[++index];
        } else if (!strcmp(argv[index], "--verify") && index + 1 < argc) {
            verify_path = argv[++index];
        } else if (!strcmp(argv[index], "--threads") && index + 1 < argc) {
            threads = (unsigned int)strtoul(argv[++index], NULL, 10);
        } else if (!strcmp(argv[index], "--max-depth") && index + 1 < argc) {
            max_depth = (unsigned int)strtoul(argv[++index], NULL, 10);
            limited = 1;
        } else if (!strcmp(argv[index], "--samples") && index + 1 < argc) {
            samples = strtoull(argv[++index], NULL, 10);
        } else if (!strcmp(argv[index], "--seed") && index + 1 < argc) {
            rng_state ^= strtoull(argv[++index], NULL, 10) * UINT64_C(0x9E3779B97F4A7C15);
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (!output == !verify_path || threads < 1 || threads > MAX_THREADS || (limited && (!max_depth || max_depth >= LOP_MAX_DEPTH))) {
        usage(argv[0]);
        return 2;
    }
    lop_init();
    printf("%u LR-axis rotations, %u left-oblique classes\n", LOP_ROTATIONS, lop.classes);
    fflush(stdout);
    if (verify_path) {
        return verify(verify_path, samples);
    }
    return build(output, threads, max_depth, limited);
}
