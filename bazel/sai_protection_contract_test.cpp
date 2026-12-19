// Compile against Bazel's selected SAI, independently of host/vendor headers.
#include <sai.h>

int main()
{
    const sai_attr_id_t attributes[] = {
        SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID,
        SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE,
        SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE,
        SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE,
    };
    const sai_bridge_port_protection_mode_t mode = SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE;
    const sai_bridge_port_protection_admin_mode_t primary = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY;
    const sai_bridge_port_protection_admin_mode_t backup = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
    const sai_bridge_port_protection_state_t state = SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY;
    (void)mode;
    (void)state;
    return attributes[0] == attributes[1] || primary == backup;
}
