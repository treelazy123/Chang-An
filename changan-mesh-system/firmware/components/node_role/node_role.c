#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "node_role.h"
const char *node_role_name(void) {
#if CONFIG_APP_ROLE_UGV_ROOT
    return "ugv_root";
#elif CONFIG_APP_ROLE_UGV
    return "ugv";
#elif CONFIG_APP_ROLE_UAV
    return "uav";
#else
    return "micro_uav";
#endif
}
const char *node_role_id(void) { return CONFIG_APP_NODE_ID; }
void node_role_radio_name(const char *node_id, char *name, size_t capacity)
{
    const char prefix[] = "ChangAn-";
    const size_t prefix_len = sizeof(prefix) - 1;
    size_t id_len = strlen(node_id);
    size_t available = capacity - sizeof(prefix);
    bool shortened = id_len > available;
    /* Preserve a distinguishing suffix if the registered ID exceeds the radio limit. */
    size_t visible = shortened ? available - 9 : id_len;
    memcpy(name, prefix, prefix_len);
    for (size_t i = 0; i < visible; ++i) {
        name[prefix_len + i] = (char)toupper((unsigned char)node_id[i]);
    }
    if (visible >= 6 && memcmp(name + prefix_len, "MICRO-", 6) == 0) {
        memcpy(name + prefix_len, "Micro", 5);
    }
    name[prefix_len + visible] = '\0';
    if (shortened) {
        uint32_t hash = UINT32_C(2166136261);
        for (size_t i = 0; i < id_len; ++i) {
            hash ^= (uint32_t)toupper((unsigned char)node_id[i]);
            hash *= UINT32_C(16777619);
        }
        snprintf(name + prefix_len + visible, 10, "-%08" PRIX32, hash);
    }
}
bool node_role_is_root(void) {
#if CONFIG_APP_ROLE_UGV_ROOT
    return true;
#else
    return false;
#endif
}
bool node_role_is_leaf(void) {
#if CONFIG_APP_ROLE_MICRO_UAV
    return true;
#else
    return false;
#endif
}
const char *node_topology_name(void) { return "chain"; }
uint8_t node_role_fixed_level(void) {
#if CONFIG_APP_ROLE_UGV_ROOT
    return 1;
#elif CONFIG_APP_ROLE_UGV
    return 2;
#elif CONFIG_APP_ROLE_UAV
    return 3;
#else
    return 4;
#endif
}
