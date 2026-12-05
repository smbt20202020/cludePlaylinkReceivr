#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Decrypts the embedded per-customer config and returns the connection URL. */
bool plr_load_url(char *out, size_t cap);
