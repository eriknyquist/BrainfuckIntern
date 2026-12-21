/* A minimal POSIX getopt() implementation in ANSI C
 *
 * This is free and unencumbered software released into the public domain.
 *
 * This implementation supports the convention of resetting the option
 * parser by assigning optind to 0. This resets the internal state
 * appropriately.
 *
 * Ref: http://pubs.opengroup.org/onlinepubs/9699919799/functions/getopt.html
 *
 * (taken from https://github.com/skeeto/getopt/blob/master/getopt.h)
 *
 * Erik Nyquist 2/11/2018: added shift_nonopt_args so that non-option arguments
 * are not required to be at the beginning of the argument list
 */

#include <ctype.h>
#include <stdio.h>
#include <string.h>

int optind = 0;
int opterr = 1;
int optopt;
char *optarg;

/* Index in argv of the first non-option argument, after shift_nonopt_args has
 * moved them all to the end. An option's argument is never taken from here
 * on, so "prog A -e" is an error (missing argument) rather than "-e A". */
static int nonopt_start;

/*
 * Returns 1 if 'arg' is an option group (e.g. "-q" or "-qe0.5"), using the
 * same test as portable_getopt, 0 otherwise
 */
static int is_option(const char *arg)
{
    return (arg[0] == '-') && isalnum((unsigned char) arg[1]);
}

/*
 * Returns 1 if the option group 'arg' ends with an option that takes its
 * argument from the next element of argv (e.g. "-e" or "-qe"), 0 otherwise.
 * An option whose argument is attached (e.g. "-e0.5") does not.
 */
static int takes_next_arg(const char *arg, const char *optstring)
{
    for (int k = 1; arg[k]; k++) {
        if (arg[k] == ':') {
            continue;
        }

        const char *opt = strchr(optstring, arg[k]);
        if (opt && (opt[1] == ':')) {
            // The rest of this element, if any, is the option's argument
            return arg[k + 1] == '\0';
        }
    }

    return 0;
}

/*
 * Move argv[i] to the end of argv, shifting the elements after it down by one
 */
static void move_to_end(int argc, char *argv[], int i)
{
    char *temp = argv[i];

    for (int j = i + 1; j < argc; j++) {
        argv[j - 1] = argv[j];
    }

    argv[argc - 1] = temp;
}

/*
 * Move all non-option arguments to the end of the argument list, keeping
 * their order, so that portable_getopt sees every option first. Option
 * arguments stay with their option. Everything after "--" is a non-option;
 * "--" itself stays between the options and the non-options.
 *
 * Returns the index of the first non-option argument (argc if there are none).
 */
static int shift_nonopt_args(int argc, char *argv[], const char *optstring)
{
    // argv[end..argc-1] holds the non-options moved so far
    int end = argc;
    int after_dashdash = 0;
    int i = 1;

    while (i < end) {
        char *arg = argv[i];

        if (!after_dashdash && (strcmp(arg, "--") == 0)) {
            after_dashdash = 1;
            i++;
        } else if (!after_dashdash && is_option(arg)) {
            // Skip the option, and its argument if that is the next element
            i += 1 + takes_next_arg(arg, optstring);
        } else {
            // Non-option: move it to the end; argv[i] is now the next element
            move_to_end(argc, argv, i);
            end--;
        }
    }

    return end;
}

int portable_getopt(int argc, char *argv[], const char *optstring)
{
    static int optpos = 1;
    char *arg;
    (void)argc;

    /* Reset? */
    if (optind == 0) {
        optind = 1;
        optpos = 1;

        /* Move all non-option arguments to the end */
        nonopt_start = shift_nonopt_args(argc, argv, optstring);
    }

    arg = argv[optind];
    if (arg && strcmp(arg, "--") == 0) {
        optind++;
        return -1;
    } else if (!arg || arg[0] != '-' || !isalnum((unsigned char) arg[1])) {
        return -1;
    } else {
        char *opt = strchr(optstring, arg[optpos]);
        optopt = arg[optpos];
        if (!opt) {
            if (opterr && *optstring != ':')
                fprintf(stderr, "%s: illegal option: %c\n", argv[0], optopt);
            return '?';
        } else if (opt[1] == ':') {
            if (arg[optpos + 1]) {
                optarg = (char *)arg + optpos + 1;
                optind++;
                optpos = 1;
                return optopt;
            } else if (argv[optind + 1] && ((optind + 1) < nonopt_start)) {
                optarg = (char *)argv[optind + 1];
                optind += 2;
                optpos = 1;
                return optopt;
            } else {
                if (opterr && *optstring != ':')
                    fprintf(stderr,
                            "%s: option requires an argument: %c\n",
                            argv[0], optopt);
                return *optstring == ':' ? ':' : '?';
            }
        } else {
            if (!arg[++optpos]) {
                optind++;
                optpos = 1;
            }
            return optopt;
        }
    }
}
