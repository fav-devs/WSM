// Test driver: the bridge without the macOS guest agent around it (same code path as
// `wsm-guest-agent bridge|drain|cmd`). OPENURL is routed to a recorder when WSM_TEST_OPENURL_LOG
// is set, so tests can see what would be opened without opening anything.
#include "../../src/wsm-guest-agent/wsm_bridge.h"
#include <stdio.h>
#include <stdlib.h>

#ifdef WSM_TEST_WITH_LINK
int wsm_link_install_bridge_hook(void);
#endif

int main(int argc, const char **argv) {
#ifdef WSM_TEST_WITH_LINK
    wsm_link_install_bridge_hook();
#endif
    return wsm_bridge_main(argc, argv);
}
