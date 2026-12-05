#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

const char *node_role_name(void);
const char *node_role_id(void);
/* Formats a registered ID. Capacity includes the terminating NUL and must be 18 or more. */
void node_role_radio_name(const char *node_id, char *name, size_t capacity);
const char *node_topology_name(void);
bool node_role_is_root(void);
bool node_role_is_leaf(void);
/* Fixed role levels: root=1, UGV=2, UAV=3, Micro=4. */
uint8_t node_role_fixed_level(void);
