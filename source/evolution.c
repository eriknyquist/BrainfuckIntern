/**
 * Brainfuck Intern (Erik Nyquist, 2023)
 * <eknyquist@gmail.com>)
 *
 * Uses a genetic algorithm to generate poorly written Brainfuck programs
 * that match user-provided test cases, by pure brute-force.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>

#include "bf_utils.h"
#include "common.h"
#include "evolution.h"

// For sig_atomic_t on all platforms, and signal() on Linux
#include <signal.h>

#if WINDOWS
#include <windows.h>
#endif


#define MUTATE_STR_SIZE              (1024)

// Number of items involved in a tournament
#define TOURNAMENT_SIZE  (12)

// If a BF program executes more than this many instructions, it will be considered timed out
#define MAX_INSTRUCTIONS_EXEC (10000)

// Alignment required by bf_program_t (8 bytes on 64-bit, due to its size_t member)
#define BF_PROG_ALIGN (_Alignof(bf_program_t))

// Round 'n' up to the next multiple of BF_PROG_ALIGN (a power of 2)
#define BF_PROG_ALIGN_UP(n) (((n) + BF_PROG_ALIGN - 1u) & ~(BF_PROG_ALIGN - 1u))

/* Size of a single BF program in the population. Programs are packed back to
 * back in one buffer, so the stride is rounded up to keep each one aligned. */
#define BF_PROG_SIZE_BYTES BF_PROG_ALIGN_UP(sizeof(bf_program_t) + config->max_program_size + 1u)

// Convert a population index to a pointer to the corresponding BF program
#define BF_PROG_INDEX(i) ((bf_program_t *) (((uint8_t *) _population) + (BF_PROG_SIZE_BYTES * (i))))

// Get a pointer to a BF program by index, in the active population
#define ACTIVE_POP(i) BF_PROG_INDEX(i + (_active_pop_index * config->population_size))

// Get a pointer to a BF program by index, in the next population
#define NEXT_POP(i)   BF_PROG_INDEX(i + ((!_active_pop_index) * config->population_size))

#define MINVAL(x, y) (((x) < (y)) ? x : y)


/* A fitness score is 64 bits: the error (how far the program's output is from
 * the test cases) in the high 32 bits, and the program length (if length is
 * being penalized, otherwise 0) in the low 32 bits. Comparing two scores
 * therefore compares the error first, and only uses length to break ties, so
 * a shorter program can never beat a more correct one. */
#define FITNESS_ERROR(f)     ((uint32_t) ((f) >> 32))
#define FITNESS_WORST        (UINT64_MAX)

/**
 * Holds the text for a single BF program, + a fitness score (lower is better)
 */
typedef struct
{
    uint64_t fitness;

    // Order in which programs were assessed (higher is newer); breaks fitness ties
    uint64_t born;

    size_t program_len;
    char text[];
} bf_program_t;

/**
 * Enumerates possible mutations for organisms during evolution
 */
typedef enum {
    /* Pick a random character and move it to a new random location */
    MUTATE_MOVE = 0,

    /* Randomly copy a character */
    MUTATE_COPY,

    /* Randomly add a character */
    MUTATE_ADD_CHAR,

    /* Randomly add some more characters */
    MUTATE_ADD_STR,

    /* Change a random character */
    MUTATE_CHANGE,

    /* Remove 1 or more contiguous characters from a random location */
    MUTATE_REMOVE_BLOCK,

    /* Remove 1 or more random characters non-contiguous characters from random locations */
    MUTATE_REMOVE_RANDOM,

    /* Swap the positions of two random characters */
    MUTATE_SWAP,

    NUM_MUTATIONS
} mutation_e;


// Set from the Ctrl-C handler, so it must be volatile sig_atomic_t
static volatile sig_atomic_t _stopped = 0;
static uint32_t _elite_border = 0u;
static uint32_t _active_pop_index = 0u;
static uint32_t _generation = 0u;

static evolution_testcase_t *_testcases = NULL;
static unsigned int _num_testcases = 0u;
static bf_program_t *_population = NULL;
static bf_program_t *_best_item;

static bool _penalize_length = false;

// Number of BF programs executed (assessed against the test cases) so far
static uint64_t _num_assessed = 0u;


#if WINDOWS
BOOL WINAPI win_sighandler(DWORD type)
{
    if (type == CTRL_C_EVENT) {
#else
static void sighandler(int signo)
{
    if (signo == SIGINT) {
#endif /* WINDOWS */
        _stopped = 1;
    }
#if WINDOWS
    return TRUE;
#endif /* WINDOWS*/
}


// qsort compare function to sort BF programs by their fitness value
static int _cmporgs(const void *a, const void *b)
{
    bf_program_t *pa = (bf_program_t *)a;
    bf_program_t *pb = (bf_program_t *)b;

    if (pa->fitness > pb->fitness)
    {
        return 1;
    }
    else if (pa->fitness < pb->fitness)
    {
        return -1;
    }

    /* Equal fitness: newer programs sort first. Without this, when many
     * programs tie (e.g. early on, when they all fail), the same program
     * stays at the top every generation and is picked as a parent over and
     * over. Preferring the newer one lets the population drift across ties
     * instead of getting stuck. */
    if (pa->born < pb->born)
    {
        return 1;
    }
    else if (pa->born > pb->born)
    {
        return -1;
    }

    return 0;
}

// Uses qsort to sort the entire population based on fitness
static void _sort_active_population(evolution_config_t *config)
{
    qsort(ACTIVE_POP(0), config->population_size, BF_PROG_SIZE_BYTES, _cmporgs);
}

// Add two error values, saturating at UINT32_MAX instead of wrapping around
static uint32_t _add_error(uint32_t error, uint32_t add)
{
    return (error <= (UINT32_MAX - add)) ? (error + add) : UINT32_MAX;
}

// Assess the fitness of a BF program by running all provided test cases.
// Lower scores are better; an error of 0 means all test cases pass.
static uint64_t _assess_bf_program(bf_program_t *prog, bool penalize_length)
{
    // Error part of the score (see FITNESS_ERROR)
    uint32_t error = 0u;

    _num_assessed++;
    prog->born = _num_assessed;

    for (unsigned int i = 0u; i < _num_testcases; i++)
    {
        char output[MAX_TESTCASE_OUTPUT_SIZE];
        int len = bf_interpret(prog->text, _testcases[i].input, _testcases[i].input_size,
                               output, MAX_TESTCASE_OUTPUT_SIZE - 1u, MAX_INSTRUCTIONS_EXEC);

        /* A program that fails, or that prints nothing when output is
         * expected, gets the worst penalty for this test case. Printing
         * nothing is correct when the expected output is empty. */
        if ((len < 0) || ((0 == len) && (0u < _testcases[i].output_size)))
        {
            error = _add_error(error, UINT32_MAX / _num_testcases);
            continue;
        }

        // Null-terminate the output
        output[len] = 0;

        /* Add a penalty for every character too many/too few that the BF
         * program generates */
        if (_testcases[i].output_size != len)
        {
            uint32_t diff = (uint32_t) abs(((int) _testcases[i].output_size) - len);
            error = _add_error(error, diff * 1000000u);
        }

        /* Add a penalty for each character in the output generated by BF program
         * that differs from the character at the same index in the desired
         * output string from the test case */
        int smallest_size = MINVAL(_testcases[i].output_size, len);
        for (int j = 0; j < smallest_size; j++)
        {
            char a = _testcases[i].output[j];
            char b = output[j];
            //uint32_t fitness_add = (uint32_t) (abs(a - b) * ((smallest_size - j) + 1)) * 1000u;
            error = _add_error(error, (uint32_t) (abs(a - b) * 1000u));
        }
    }

    uint64_t fitness = ((uint64_t) error) << 32;

    // Length goes in the low 32 bits, so it only breaks ties between equal errors
    if (penalize_length)
    {
        fitness |= (uint64_t) MINVAL(prog->program_len, (size_t) UINT32_MAX);
    }

    return fitness;
}

// Return the fittest of #TOURNAMENT_SIZE randomly selected organisms
static bf_program_t *_tournament(evolution_config_t *config)
{
    bf_program_t *curr;
    bf_program_t *best;
    uint32_t org;

    org = randrange(0u, config->population_size - 1u);
    best = curr = ACTIVE_POP(org);

    // The first pick is above; pick the rest, for TOURNAMENT_SIZE picks in total
    uint32_t tournament_size = MINVAL(TOURNAMENT_SIZE, config->population_size);
    for (uint32_t i = 1u; i < tournament_size; i++)
    {
        org = randrange(0u, config->population_size - 1u);
        curr = ACTIVE_POP(org);

        if (curr->fitness < best->fitness)
        {
            best = curr;
        }
    }

    return best;
}

// Create 2 new BF programs by randomly combining slices from 2 existing BF programs
static int _breed(evolution_config_t *config, bf_program_t *p1, bf_program_t *p2,
                  bf_program_t *c1, bf_program_t *c2)
{
    /* Split each parent randomly between the 1st and 3rd quarter */
    uint32_t p1i = randrange(p1->program_len / 4u, (p1->program_len / 4u) * 3u);
    uint32_t p2i = randrange(p2->program_len / 4u, (p2->program_len / 4u) * 3u);

    /* Copy 1st half of p1 to 1st half of c1 */
    memcpy(c1->text, p1->text, p1i);
    c1->program_len = p1i;

    /* Copy 2nd half of p2 to 2nd half of c1 */
    size_t copy_size = MINVAL(config->max_program_size - c1->program_len, p2->program_len - p2i);
    memcpy(c1->text + p1i, p2->text + p2i, copy_size);
    c1->program_len += copy_size;

    /* Copy 1st half of p2 to 1st half of c2 */
    memcpy(c2->text, p2->text, p2i);
    c2->program_len = p2i;

    /* Copy 2nd half of p1 to 2nd half of c2 */
    copy_size = MINVAL(config->max_program_size - c2->program_len, p1->program_len - p1i);
    memcpy(c2->text + p2i, p1->text + p1i, copy_size);
    c2->program_len += copy_size;

    // Make sure both new programs are at least BF_MIN_PROG_SIZE
    if (BF_MIN_PROG_SIZE > c1->program_len)
    {
        int added = bf_rand_syms(c1->text + c1->program_len,
                                 BF_MIN_PROG_SIZE - c1->program_len, -1);
        if (added <= 0)
        {
            bfi_log("failed to generate random BF characters");
            return -1;
        }
        c1->program_len += added;
    }

    if (BF_MIN_PROG_SIZE > c2->program_len)
    {
        int added = bf_rand_syms(c2->text + c2->program_len,
                                 BF_MIN_PROG_SIZE - c2->program_len, -1);
        if (added <= 0)
        {
            bfi_log("failed to generate random BF characters");
            return -1;
        }
        c2->program_len += added;
    }

    c1->text[c1->program_len] = 0;
    c2->text[c2->program_len] = 0;

    return 0;
}

/**
 * Insert substring into organism program string
 *
 * @param org   organism that holds the program string (BF program object)
 * @param sub   the substring to insert
 * @param size  substring size
 * @param i     index in program string to insert after
 */
static int _insert_substring(evolution_config_t *config, bf_program_t *org, char *sub, int size, int i)
{
    if (i >= org->program_len)
    {
        return -1;
    }

    if ((org->program_len + size) > config->max_program_size)
    {
        return -1;
    }

    /* Move up chunk after substring location */
    memmove(org->text + i + size, org->text + i, org->program_len - i);

    /* Insert substring */
    memcpy(org->text + i, sub, size);

    org->program_len += size;
    org->text[org->program_len] = 0;

    return 0;
}

/**
 * Remove a slice from an organism's program string
 *
 * @param org   organism that holds the program string (BF program object)
 * @param i     first index of slice in program string
 * @param size  number of characters in slice
 */
static void _snip_slice(bf_program_t *org, int i, int size)
{
    if ((i + size) > org->program_len)
    {
        size = org->program_len - i;
    }

    if (0 == size)
    {
        return;
    }

    if ((size + BF_MIN_PROG_SIZE) > org->program_len)
    {
        // Don't snip if it means removing too many characters
        return;
    }

    /* Move remaining chunk back to cover slice */
    memmove(org->text + i, org->text + i + size, org->program_len - (i + size));

    org->program_len -= size;
    org->text[org->program_len] = 0;
}

static int _mutate(evolution_config_t *config, bf_program_t *org)
{
    char buf[MUTATE_STR_SIZE];
    int size;
    uint32_t randlen;

    uint32_t j;
    uint32_t i = randrange(1u, org->program_len);
    uint32_t m = randrange(0u, NUM_MUTATIONS - 1u);
    char c;

    switch(m)
    {
        case MUTATE_SWAP:
        {
            /* Pick two random characters and swap their positions */
            uint32_t j = randrange(1, org->program_len);
            char ci = org->text[i - 1];
            org->text[i - 1] = org->text[j - 1];
            org->text[j - 1] = ci;
        }
        break;

        /* Move a random character to a new location */
        case MUTATE_MOVE:
            if (org->program_len <= 2)
            {
                // Not enough characters for this mutation
                break;
            }

            /* Remove the character at index i - 1, then insert it at index
             * j - 1. j == i would put it back where it was, so exclude that
             * (when i == program_len, i is outside j's range anyway) */
            j = randrange_except(1u, org->program_len - 1, i);
            c = org->text[i - 1];

            _snip_slice(org, i - 1, 1);

            if (_insert_substring(config, org, &c, 1, j - 1) < 0)
            {
                // Not enough space to insert, error
                bfi_log("Not enough space to insert substring");
                return -1;
            }

        break;

        /* Randomly copy a character */
        case MUTATE_COPY:
            if ((org->program_len <= 1) || (org->program_len == config->max_program_size))
            {
                // Not enough / too many characters for this mutation
		break;
            }

            j = randrange_except(1, org->program_len, i);
            c = org->text[i - 1];

            if (_insert_substring(config, org, &c, 1, j - 1) < 0)
            {
                // Not enough space to insert, abort silently
                return 0;
            }

        break;

        /* Randomly add a character */
        case MUTATE_ADD_CHAR:
            if (org->program_len == config->max_program_size)
            {
                // Too many characters for this mutation
		break;
            }

            c = bf_rand_sym();

            if (_insert_substring(config, org, &c, 1, i - 1) < 0)
            {
                // Not enough space to insert, abort silently
                return 0;
            }

        break;

        /* Randomly add some more characters */
        case MUTATE_ADD_STR:
        {
            int stringlen = MINVAL(MUTATE_STR_SIZE - 1, config->max_program_size - org->program_len);
            if (0 < stringlen)
            {
                size = bf_rand_syms(buf, 1, stringlen);

                if (_insert_substring(config, org, buf, size, i - 1) < 0)
                {
                    // Not enough space to insert, abort silently
                    return 0;
                }
            }
        }
        break;

        /* Change between 1-10 random characters */
        case MUTATE_CHANGE:
            randlen = randrange(1u, 10u);
            for (uint32_t count = 0u; count < randlen; count++)
            {
                i = randrange(1, org->program_len);
                org->text[i - 1] = bf_rand_sym();
            }
        break;

        /* Randomly remove 1 or more contingious characters */
        case MUTATE_REMOVE_BLOCK:
            randlen = randrange(1u, org->program_len / 2u);
            i = randrange(0u, org->program_len - randlen);
            _snip_slice(org, i, randlen);

        break;

        /* Randomly remove 1 or more non-contingous characters from wherever */
        case MUTATE_REMOVE_RANDOM:
            randlen = randrange(1u, org->program_len / 2u);
            for (uint32_t count = 0u; count < randlen; count++)
            {
                i = randrange(1u, org->program_len);
                _snip_slice(org, i - 1, 1);
            }
        break;
    }

    return 0;
}

// Evolve the active population until the next population is full
static int _evolve(evolution_config_t *config)
{
    uint32_t nextpos = 0;
    uint32_t activepos = 0u;

    // Always copy over the fittest program
    memcpy(NEXT_POP(nextpos++), ACTIVE_POP(0), BF_PROG_SIZE_BYTES);

    for (; activepos < _elite_border; activepos++)
    {
        bool new_items_added = false;

        if (nextpos >= (config->population_size - 1u))
        {
            // next population is full, we're done with this loop
            break;
        }

        /* Pick two elite items; one based on fitness within the overall
         * population, and one based on fitness with a smaller randomly-selected group */
        bf_program_t *curr1 = ACTIVE_POP(activepos);
        bf_program_t *curr2 = curr1;

        while (curr1 == curr2)
        {
           curr2 = _tournament(config);
        }

        // get pointers to 2 empty items from next population
        bf_program_t *next1 = NEXT_POP(nextpos++);
        bf_program_t *next2 = NEXT_POP(nextpos++);

        if ((randfloat() <= config->crossover) || (0u == activepos))
        {
            if (0 > _breed(config, curr1, curr2, next1, next2))
            {
                return -1;
            }

            new_items_added = true;
        }
        else
        {
            // Copy the 2 elite organisms as-is without breeding
            memcpy(next1, curr1, BF_PROG_SIZE_BYTES);
            memcpy(next2, curr2, BF_PROG_SIZE_BYTES);
        }

        if (randfloat() <= config->mutation)
        {
            // Mutate both new organisms
            if (_mutate(config, next1) < 0)
            {
                return -1;
            }

            if (_mutate(config, next2) < 0)
            {
                return -1;
            }

            new_items_added = true;
        }

        if (new_items_added)
        {
            next1->fitness = _assess_bf_program(next1, _penalize_length || config->always_penalize_length);
            next2->fitness = _assess_bf_program(next2, _penalize_length || config->always_penalize_length);
        }
    }

    /* If the elite have been used up and the next population still has room,
     * fill it with the programs ranked just below the elite, copied over
     * unchanged. Only offspring of the elite are bred and mutated: these
     * survivors keep their (still correct) fitness, and stay available as
     * tournament partners for breeding. */
    int next_remaining = config->population_size - nextpos;
    if (0 < next_remaining)
    {
        int copy_index = activepos;
        int copy_count = next_remaining;
        int active_remaining = config->population_size - copy_index;

        if (active_remaining < next_remaining)
        {
            copy_count = active_remaining;
        }

        memcpy(NEXT_POP(nextpos), ACTIVE_POP(copy_index), BF_PROG_SIZE_BYTES * copy_count);

        nextpos += copy_count;

        /* If we still haven't filled up the next population, then generate some
         * new random BF programs */
        while (nextpos < config->population_size)
        {
            bf_program_t *prog = NEXT_POP(nextpos++);
            prog->program_len = bf_rand_syms(prog->text, BF_MIN_PROG_SIZE, config->max_program_size);
            prog->fitness = _assess_bf_program(prog, _penalize_length || config->always_penalize_length);
        }
    }

    return 0;
}

/**
 * @see evolution.h
 */
int evolve_bf_program(evolution_testcase_t *testcases, unsigned int num_testcases,
                      evolution_config_t *config, evolution_output_t *output)
{
    if ((NULL == testcases) || (NULL == config) || (NULL == output) || (0u == num_testcases))
    {
        return -1;
    }

    /* max_program_size is reduced by 1 below to leave room for the null
     * terminator, and must still fit a program of BF_MIN_PROG_SIZE */
    if ((size_t) MIN_MAX_PROGRAM_SIZE > config->max_program_size)
    {
        bfi_log("Max. BF program size must be at least %d", MIN_MAX_PROGRAM_SIZE);
        return -1;
    }

    // Below this, no new programs could ever be added, so nothing would evolve
    if ((uint32_t) MIN_POPULATION_SIZE > config->population_size)
    {
        bfi_log("Population size must be at least %d", MIN_POPULATION_SIZE);
        return -1;
    }

#if WINDOWS
    if (!SetConsoleCtrlHandler(win_sighandler, TRUE)) {
#else
    if (signal(SIGINT, sighandler) == SIG_ERR) {
#endif /* WINDOWS */
        bfi_log("Can't catch Ctrl-C signal");
        return -1;
    }

    _testcases = testcases;
    _num_assessed = 0u;
    _num_testcases = num_testcases;
    _elite_border = (unsigned int) (((float) config->population_size) * config->elitism);

    /* Only the elite produce new programs, so with no elite the population
     * would never change: always select at least 1 */
    if (0u == _elite_border)
    {
        _elite_border = 1u;
    }

    // Account for null terminator
    config->max_program_size -= 1u;

    // Two populations plus the best item: make sure the total size fits in a size_t
    uint64_t num_items = (((uint64_t) config->population_size) * 2u) + 1u;
    if (num_items > (SIZE_MAX / BF_PROG_SIZE_BYTES))
    {
        bfi_log("Population size and max. BF program size are too large");
        return -1;
    }

    size_t alloc_size = ((size_t) num_items) * BF_PROG_SIZE_BYTES;

    char sizebuf[64];
    hrsize(alloc_size, sizebuf, sizeof(sizebuf));
    bfi_log("%s allocated", sizebuf);

    bfi_log("elitism=%.2f, crossover=%.2f, mutation=%.2f",
            config->elitism, config->crossover, config->mutation);
    bfi_log("population_size=%u, max_program_size=%zu, optimization_generations=%d",
            config->population_size, config->max_program_size,
            config->num_optimization_gens);

    fflush(stdout);

    _population = malloc(alloc_size);

    if (NULL == _population)
    {
        bfi_log("Failed to allocate memory");
        return -1;
    }

    // Pre-calculate pointer to best item buffer
    _best_item = (bf_program_t *) (((uint8_t *) _population) + (BF_PROG_SIZE_BYTES * config->population_size * 2));
    /* Start with a valid, empty best program, in case evolution is stopped
     * (Ctrl-C) before the first generation finishes */
    _best_item->fitness = FITNESS_WORST;
    _best_item->program_len = 0u;
    _best_item->text[0] = '\0';

    /* Generate initial population of completely random BF programs. This can
     * take a while for a large population, so stop early on Ctrl-C */
    for (unsigned int i = 0; (i < config->population_size) && !_stopped; i++)
    {
        bf_program_t *prog = ACTIVE_POP(i);
        prog->program_len = bf_rand_syms(prog->text, BF_MIN_PROG_SIZE, config->max_program_size);
        prog->fitness = _assess_bf_program(prog, _penalize_length || config->always_penalize_length);
    }

    // If stopped early, the population is incomplete: don't sort it (the main loop won't run)
    if (!_stopped)
    {
        _sort_active_population(config);
    }


    unsigned int optgen_count = 0u;  // Number of optimization generations we've done
    bool optimizing = false;         // Flag to indicate whether we're in the optimization stage

    while (!_stopped)
    {
        /* Evolve active population to build next population.
         * Function returns when next population is full and ready to
         * be switched in.  */
        if (0 > _evolve(config))
        {
            bfi_log("Error: _evolve returned -1");
            free(_population);
            return -1;
        }

        // Switch to next population
        _active_pop_index = !_active_pop_index;

        // Sort new population
        _sort_active_population(config);

        // See if we have a new fittest item
        if (ACTIVE_POP(0)->fitness < _best_item->fitness)
        {
            memcpy(_best_item, ACTIVE_POP(0), BF_PROG_SIZE_BYTES);

            if (!config->quiet)
            {
                bfi_log("(stage %d) gen. #%u, fitness %u, length %zu, %s", ((int) optimizing) + 1,
                        _generation, FITNESS_ERROR(_best_item->fitness), _best_item->program_len,
                        _best_item->text);
                fflush(stdout);
            }
        }

        _generation++;

        if ((0u == FITNESS_ERROR(_best_item->fitness)) && !optimizing)
        {
            // If all test cases pass, check if we need to do any optimzation passes
            if (0 == config->num_optimization_gens)
            {
                _stopped = 1;
            }
            else
            {
                bfi_log("%s optimizing for length", config->always_penalize_length ? "continue" : "start");
                fflush(stdout);

                _penalize_length = true;
                optimizing = true;

                // Re-assess fitness of all items, now that we are optimizing for length
                for (unsigned int i = 0; i < config->population_size; i++)
                {
                    bf_program_t *prog = ACTIVE_POP(i);
                    prog->fitness = _assess_bf_program(prog, _penalize_length || config->always_penalize_length);
                }

                _best_item->fitness = _assess_bf_program(_best_item, _penalize_length || config->always_penalize_length);

                // Re-sort
                _sort_active_population(config);

                /* Re-select best item. Error is compared before length, and a
                 * program with error 0 is in the population, so this one
                 * still passes all test cases */
                memcpy(_best_item, ACTIVE_POP(0), BF_PROG_SIZE_BYTES);
            }
        }
        else if (optimizing)
        {
            // If in optimization passes, check if we're ready to stop
            if (0 < config->num_optimization_gens)
            {
                if (++optgen_count >= config->num_optimization_gens)
                {
                    _stopped = 1;
                }
            }
        }
    }

    // populate output
    /* Count the programs actually executed: programs copied unchanged into the
     * next generation are not run again */
    output->num_bf_programs = _num_assessed;
    (void) memcpy(output->bf_program, _best_item->text, _best_item->program_len + 1u);

    free(_population);

    return 0;
}
