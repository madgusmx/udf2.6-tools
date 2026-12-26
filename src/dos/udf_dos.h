/*
 * udf_dos.h - MS-DOS (DJGPP): the drives udf26 reaches by itself (drive.c, aspi.c).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>

/* IDE0..IDE3 or ASPIn: picks that drive for the device layer (udf_usbhost.h) */
bool udf_dos_drive(const char *name);
bool udf_dos_aspi_drive(const char *name);
/* every CD, DVD and BD drive found, by name and model (say may be NULL); the
 * first one's name in first (when given); how many */
int udf_dos_list(void (*say)(const char *name, const char *model), char *first, size_t first_size);
int udf_dos_aspi_list(void (*say)(const char *name, const char *model), char *first, size_t first_size);
