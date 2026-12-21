/**
 * Brainfuck Intern (Erik Nyquist, 2023)
 * <eknyquist@gmail.com>)
 *
 * Uses a genetic algorithm to generate poorly written Brainfuck programs
 * that match user-provided test cases, by pure brute-force.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "common.h"

#define TAPE_SIZE  300000

#define STACK_SIZE 2048

#define index_valid(i) (i >= 0 && i < TAPE_SIZE)

#define BF_NUM_SYMS (8)

static int stack[STACK_SIZE];

/* The tape is static (zeroed at startup) rather than cleared in full for
 * every run: most programs only touch a few cells, and clearing all
 * TAPE_SIZE bytes each time used to dominate the runtime. Instead, each run
 * records the lowest and highest cell it wrote to, and the next run clears
 * just that range before starting. dirty_lo > dirty_hi means nothing was
 * written. */
static unsigned char tape[TAPE_SIZE];
static int dirty_lo = TAPE_SIZE;
static int dirty_hi = -1;

// Record a write to cell 'i' (which must be a valid index)
#define mark_dirty(i)                \
    do {                             \
        if ((i) < dirty_lo) dirty_lo = (i); \
        if ((i) > dirty_hi) dirty_hi = (i); \
    } while (0)

static unsigned int pos;
static const char *syms = "+-<>.[],";

#define stack_pop() ((pos == 0) ? -1 : stack[--pos])
#define stack_peek() ((pos == 0) ? -1 : stack[pos - 1])


static int stack_push(int val)
{
    if (pos >= STACK_SIZE)
    {
        return -1;
    }

    stack[pos++] = val;
    return 0;
}


/**
 * @see bf_utils.h
 */
char bf_rand_sym(void)
{
    return syms[pcg32_rand() % BF_NUM_SYMS];
}

/**
 * @see bf_utils.h
 */
int bf_rand_syms(char *output, int min_size, int max_size)
{
    int size;

    if (max_size < 0)
    {
        size = min_size;
    }
    else
    {
        size = randrange(min_size, max_size);
    }

    for (int i = 0; i < size; i++)
    {
        output[i] = bf_rand_sym();
    }

    output[size] = 0;

    if (size == 0)
    {
        return -1;
    }

    return size;
}

/**
 * Count the number of characters following the first character that are the
 * same as the first character
 *
 * @param s  pointer to string, positioned at the character to check for
 *           duplicates after
 * @return  number of duplicates after first character
 */
static int count_dupes_ahead(char *s)
{
    int i;

    for (i = 1; s[i]; i++)
    {
        if (s[i] != *s)
        {
            break;
        }
    }

    return i - 1;
}

/**
 * @see bf_utils.h
 */
int bf_interpret(char *prog, char *input, size_t input_len, char *output, size_t max_output,
                 int max_instructions)
{
    int depth = 0;

    /* No. of instructions executed */
    int ep;

    /* Index of current instruction */
    int i;

    /* Index to current instruction in program */
    int p = 0;

    /* Index to current position in output buffer */
    int out = 0;

    /* Index to current position in input buffer */
    int in = 0;

    int dupes;

    /* Clear only the cells the previous run wrote to. Doing this here, rather
     * than at the end of a run, covers every early return below */
    if (dirty_lo <= dirty_hi)
    {
        memset(tape + dirty_lo, 0, (size_t) (dirty_hi - dirty_lo + 1));
    }

    dirty_lo = TAPE_SIZE;
    dirty_hi = -1;
    pos = 0;

    for(i = 0, ep = 0; prog[i]; i++, ep++)
    {
        // 0 means no limit
        if ((max_instructions > 0) && (ep >= max_instructions))
        {
            return -1;
        }

        switch (prog[i])
        {
            case '+':
            {
                if (!index_valid(p))
                {
                    return -1;
                }

                dupes = count_dupes_ahead(prog + i);
                tape[p] = (tape[p] + dupes + 1) % 256;
                mark_dirty(p);
                i += dupes;
                break;
            }
            case '-':
            {
                if (!index_valid(p))
                {
                    return -1;
                }

                dupes = count_dupes_ahead(prog + i);
                // Unsigned arithmetic wraps modulo 256, matching standard BF cells
                tape[p] = (unsigned char)(tape[p] - (dupes + 1));
                mark_dirty(p);

                i += dupes;
                break;
            }
            case '<':
            {
                dupes = count_dupes_ahead(prog + i);
                p -= (dupes + 1);
                i += dupes;
                break;
            }
            case '>':
            {
                dupes = count_dupes_ahead(prog + i);
                p += (dupes + 1);
                i += dupes;
                break;
            }
            case '.':
            {
                if (!index_valid(p))
                {
                    return -1;
                }

                if (out >= max_output)
                {
                    return -1;
                }

                output[out++] = tape[p];
                break;
            }
            case ',':
            {
                if (!index_valid(p))
                {
                    return -1;
                }

                if (in >= input_len)
                {
                    return -1;
                }

                tape[p] = input[in++];
                mark_dirty(p);
                break;
            }
            case '[':
            {
                if (!index_valid(p))
                {
                    return -1;
                }

                if (tape[p])
                {
                    // Ignore obvious infinite loops
                    if (prog[i + 1] == ']')
                    {
                        return -1;
                    }

                    if (stack_push(i) < 0)
                    {
                        return -1;
                    }

                    depth++;

                }
                else
                {
                    unsigned int inner_depth = 1;

                    while(inner_depth > 0)
                    {
                        i++;

                        if (!prog[i])
                        {
                            return -1;
                        }

                        if (prog[i] == ']')
                        {
                            inner_depth--;
                        }
                        else if (prog[i] == '[')
                        {
                            inner_depth++;
                        }
                    }
                }

                break;
            }
            case ']':
            {
                if (!index_valid(p))
                {
                    return -1;
                }

                if (depth <= 0)
                {
                    return -1;
                }

                if (tape[p])
                {
                    int start;

                    if ((start = stack_peek()) < 0)
                    {
                        return -1;
                    }

                    i = start;
                }
                else
                {
                    (void)stack_pop();
                    depth--;
                }

                break;
            }
        }
    }

    if (depth != 0)
    {
        return -1;
    }

    if (out > 0)
    {
        output[out] = 0;
    }

    return out;
}
