# Guest-side binaries. Build inside the macOS guest with the Command Line Tools (clang, no Xcode).
#   make            wsm-guest-agent, wsm_notify and wsm_apps
#   sh build-all.sh every helper, signed (what `wsmg build` / `wsmg install` run)
#   WSM Link Router.app is built by link_router/build-link-router.sh (bundle + signing)
#   make check      the platform-independent unit tests (also run on Linux: sh tests/guest/run-all.sh)
CC = clang
CFLAGS = -O2 -Wall -Wextra -fobjc-arc
FRAMEWORKS = -framework Foundation -framework AppKit -framework CoreGraphics -framework CoreServices

COMMON = common/wsm_b64.c common/wsm_json.c common/wsm_outbox.c common/wsm_hostcmd.c common/wsm_apps.c common/wsm_clip.c common/wsm_ui.c
NOTIFY = notify/wsm_bplist.c notify/wsm_notify_core.c notify/wsm_notify_tap.c
LINK = link_router/wsm_link.c link_router/wsm_link_open.c

all: wsm-guest-agent wsm_notify wsm_apps

wsm-guest-agent: wsm_guest_agent.m wsm_bridge.c $(COMMON) $(LINK)
	$(CC) $(CFLAGS) -I. wsm_guest_agent.m wsm_bridge.c $(COMMON) $(LINK) -o wsm-guest-agent $(FRAMEWORKS)

wsm_notify: notify/wsm_notify.m $(NOTIFY) $(COMMON)
	$(CC) $(CFLAGS) -I. notify/wsm_notify.m $(NOTIFY) $(COMMON) -o wsm_notify -framework Foundation -framework AppKit -lsqlite3

wsm_apps: wsm_apps.m $(COMMON)
	$(CC) $(CFLAGS) -I. wsm_apps.m $(COMMON) -o wsm_apps -framework Foundation -framework AppKit -framework CoreGraphics -framework ApplicationServices

check:
	sh ../../tests/guest/run-all.sh

clean:
	rm -f wsm-guest-agent wsm_notify wsm_apps

.PHONY: all check clean
