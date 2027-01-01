/*
 * test_check.h — tiny CHECK macro shared by the rtl8111 host tests
 */

#pragma once

#include <stdio.h>

extern int failures;
extern int checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)
