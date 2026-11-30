#pragma once
#include <stdbool.h>
#include <stddef.h>

/* registers the "fs" remote command (remote_fs.c) */
void tab5_storage_remote_register(void);
bool tab5_storage_sd_card_cid(char *name, size_t len);
