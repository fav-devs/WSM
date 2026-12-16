# Guest-side binaries. Build inside the macOS guest with the Command Line Tools (clang, no Xcode).
#   make            wsm-agent (every module that needs a macOS permission: modes winshot, apps, notify, netwatch,
#                   winbus, guest, sim) unsigned, for a quick local compile; `sh build-all.sh` signs it and writes the
#                   legacy-name shims
#   sh build-all.sh every helper, signed (what `wsmg build` / `wsmg install` run)
#   WSM Link Router.app is built by link_router/build-link-router.sh (bundle + signing)
#   make check      the platform-independent unit tests (also run on Linux: sh tests/guest/run-all.sh)
CC = clang
CFLAGS = -O2 -Wall -Wextra -fobjc-arc -mmacosx-version-min=12.0
FRAMEWORKS = -framework Foundation -framework AppKit -framework CoreGraphics -framework CoreServices -framework ImageIO 	-framework UniformTypeIdentifiers -framework ScreenCaptureKit -framework ApplicationServices -framework CoreMedia 	-framework CoreVideo -framework IOKit -framework CoreFoundation -lcompression -lsqlite3

COMMON = common/wsm_b64.c common/wsm_json.c common/wsm_outbox.c common/wsm_hostcmd.c common/wsm_apps.c common/wsm_clip.c common/wsm_ui.c common/wsm_motion.c
NOTIFY = notify/wsm_bplist.c notify/wsm_notify_core.c notify/wsm_notify_tap.c
LINK = link_router/wsm_link.c link_router/wsm_link_open.c
MODES = wsm_agent_main.m wsm_winshot.m wsm_apps.m notify/wsm_notify.m wsm_netwatch.m wsm_guest_agent.m wsm_bridge.c \
        wsm_sim.m common/wsm_sim.c
# the window bus relay needs the bus contract (../wsm-runtime/include/wsm/bus in the repository)
BUS = window/wsm_winbus_mac.c window/wsm_winbus_core.c bus/wsm_bus_client.c bus/wsm_bus_ring.c
BUSFLAGS = -DWSM_WITH_WINBUS -Iwindow -Ibus -I../wsm-runtime/include/wsm/bus

all: wsm-agent

wsm-agent: $(MODES) $(NOTIFY) $(COMMON) $(LINK) $(BUS)
	$(CC) $(CFLAGS) -I. $(BUSFLAGS) $(MODES) $(BUS) $(NOTIFY) $(COMMON) $(LINK) -o wsm-agent $(FRAMEWORKS)

check:
	sh ../../tests/guest/run-all.sh

clean:
	rm -f wsm-agent

.PHONY: all check clean
