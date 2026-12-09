# Guest-side binaries. Build inside the macOS guest with the Command Line Tools (clang, no Xcode).
#   make            wsm-guest-agent and wsm_notify
#   WSM Link Router.app is built by link_router/build-link-router.sh (bundle + signing)
#   make check      the platform-independent unit tests (also run on Linux: sh tests/guest/run-all.sh)
CC = clang
CFLAGS = -O2 -Wall -Wextra -fobjc-arc
FRAMEWORKS = -framework Foundation -framework AppKit -framework CoreGraphics -framework CoreServices

COMMON = common/wsm_b64.c common/wsm_json.c common/wsm_outbox.c common/wsm_hostcmd.c
NOTIFY = notify/wsm_bplist.c notify/wsm_notify_core.c notify/wsm_notify_tap.c
LINK = link_router/wsm_link.c link_router/wsm_link_open.c

all: wsm-guest-agent wsm_notify

wsm-guest-agent: wsm_guest_agent.m wsm_bridge.c $(COMMON) $(LINK)
	$(CC) $(CFLAGS) -I. wsm_guest_agent.m wsm_bridge.c $(COMMON) $(LINK) -o wsm-guest-agent $(FRAMEWORKS)

wsm_notify: notify/wsm_notify.m $(NOTIFY) $(COMMON)
	$(CC) $(CFLAGS) -I. notify/wsm_notify.m $(NOTIFY) $(COMMON) -o wsm_notify -framework Foundation -framework AppKit -lsqlite3

check:
	sh ../../tests/guest/run-all.sh

clean:
	rm -f wsm-guest-agent wsm_notify

.PHONY: all check clean
