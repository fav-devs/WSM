// Test driver: the bridge without the macOS guest agent around it (same code path as
// `wsm-guest-agent bridge|drain|cmd|route|emit-url`). Built with -DWSM_TEST_WITH_LINK
// -DWSM_TEST_HOOKS, OPENURL and route write to $WSM_TEST_OPENURL_LOG instead of opening anything.
#include "../../src/wsm-guest-agent/wsm_bridge.h"
#ifdef WSM_TEST_WITH_LINK
#include "../../src/wsm-guest-agent/link_router/wsm_link_open.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, const char **argv) {
#ifdef WSM_TEST_WITH_LINK
    wsm_link_install_bridge_hook();
    if (argc >= 2 && (!strcmp(argv[1], "route") || !strcmp(argv[1], "emit-url"))) return wsm_link_main(argc, argv);
#endif
    return wsm_bridge_main(argc, argv);
}
