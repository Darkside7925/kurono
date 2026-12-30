// only_kurono.h: a program that attacks the services of the system it runs on, or its rights, must
// refuse to start anywhere else than in kurono: on a linux it would attack that one.
#pragma once
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
static inline int only_kurono(const char* who) {
    struct stat st;
    if (stat("/system/bin", &st) == 0) return 1;
    fprintf(stderr, "%s: only runs inside kurono, nothing done\n", who);
    return 0;
}
