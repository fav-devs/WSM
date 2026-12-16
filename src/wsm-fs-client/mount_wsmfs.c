/*
 * mount_wsmfs - user-space mount helper for WsmFsClient.kext (file-system type "wsmfs").
 *
 *   sudo ./mount_wsmfs [-o fake] [-o ttl=<ms>] [-o uid=<n>] [-o gid=<n>] [-o ro] none <dir>
 *
 * Owner defaults to $SUDO_UID/$SUDO_GID (the user who ran sudo), else the caller. "fake" mounts the in-memory
 * self-test host (only in WSMFS_SELFTEST builds; it is read-only, so use -o ro). Read-write unless -o ro.
 */
#include <sys/param.h>
#include <sys/mount.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "wsmfs_mount_args.h"

static void
usage(void)
{
	fprintf(stderr, "usage: mount_wsmfs [-o fake|ttl=ms|uid=n|gid=n|ro|xattr] special node\n");
	exit(64);
}

int
main(int argc, char **argv)
{
	struct wsmfs_mount_args a;
	char node[MAXPATHLEN];
	const char *e;
	int ch, mflags = 0;

	memset(&a, 0, sizeof(a));
	a.magic = WSMFS_ARGS_MAGIC;
	a.version = WSMFS_ARGS_VERSION;
	a.attr_ttl_ms = -1;
	a.uid = (e = getenv("SUDO_UID")) ? (uint32_t)strtoul(e, NULL, 10) : getuid();
	a.gid = (e = getenv("SUDO_GID")) ? (uint32_t)strtoul(e, NULL, 10) : getgid();
	while ((ch = getopt(argc, argv, "o:")) != -1) {
		char *opts, *o;
		if (ch != 'o') usage();
		opts = strdup(optarg);
		for (o = strtok(opts, ","); o; o = strtok(NULL, ",")) {
			if (!strcmp(o, "fake")) a.flags |= WSMFS_MNT_FAKE;
			else if (!strcmp(o, "noxattr")) a.flags &= ~WSMFS_MNT_XATTR;   /* the default */
			else if (!strcmp(o, "xattr")) a.flags |= WSMFS_MNT_XATTR;
			else if (!strncmp(o, "ttl=", 4)) a.attr_ttl_ms = atoi(o + 4);
			else if (!strncmp(o, "uid=", 4)) a.uid = (uint32_t)strtoul(o + 4, NULL, 10);
			else if (!strncmp(o, "gid=", 4)) a.gid = (uint32_t)strtoul(o + 4, NULL, 10);
			else if (!strcmp(o, "rdonly") || !strcmp(o, "ro")) mflags |= MNT_RDONLY;
			else { fprintf(stderr, "mount_wsmfs: unknown option %s\n", o); usage(); }
		}
		free(opts);
	}
	argc -= optind;
	argv += optind;
	if (argc != 2) usage();
	if (realpath(argv[1], node) == NULL) {
		fprintf(stderr, "mount_wsmfs: %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (mount("wsmfs", node, mflags, &a) != 0) {
		fprintf(stderr, "mount_wsmfs: mount on %s: %s\n", node, strerror(errno));
		return 1;
	}
	return 0;
}
