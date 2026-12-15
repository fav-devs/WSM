// Glue between the link routing core, the outbox and the Mac (see wsm_link_open.c).
#ifndef WSM_LINK_OPEN_H
#define WSM_LINK_OPEN_H

#ifdef __cplusplus
extern "C" {
#endif

// Queues "U <base64(url)>" for the host. Returns 0, or -1 (unclean URL, outbox not writable).
int wsm_link_queue(const char *support, const char *url);
// OPENURL handler: allow-list check, loop-guard record, then open in the Mac GUI session.
// Returns 0 (opened), 1 (refused) or -1 (could not open).
int wsm_link_openurl(const char *support, const char *url);
// Makes the bridge handle OPENURL with wsm_link_openurl.
int wsm_link_install_bridge_hook(void);
// `wsm-guest-agent route [--dry-run] <url>` and `wsm-guest-agent emit-url <url>`.
int wsm_link_main(int argc, const char **argv);
// Opens url with the app bundle (or the default app when bundle is ""), in the GUI session.
int wsm_link_open_in_gui(const char *bundle, const char *url);

#ifdef __cplusplus
}
#endif
#endif
