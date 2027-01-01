/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_version.h
 * @brief  Marks the Ingot repository's copy of the code and its release version. The file format
 *         version is INGOT_VERSION in container/ingot_format.h.
 *
 * @status Active
 * @issues None
 * @todo   None
 */
#ifndef INGOT_VERSION_H
#define INGOT_VERSION_H

/* Only this repository's copy defines INGOT_REPO; Foundry's frozen ingot/ has no such macro, so a
 * consumer can check at compile time which copy "ingot/..." resolved to. ingot_error.h includes it. */
#define INGOT_REPO 1
#define INGOT_VERSION_MAJOR 0
#define INGOT_VERSION_MINOR 1

#endif /* INGOT_VERSION_H */
