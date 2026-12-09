/*
 * mount_wsmfs - tiny user-space mount helper for the WsmFs kext.
 *
 * macOS mount(8) runs "mount_<type>" (from /sbin, /usr/sbin or
 * /System/Library/Filesystems/<type>.fs/Contents/Resources) for `mount -t <type>`.
 * This helper can also be run directly:
 *
 *     sudo ./mount_wsmfs none /tmp/wsmfs-mnt
 *
 * Usage: mount_wsmfs [-o options] special node   (options and special are ignored)
 */
#include <sys/param.h>
#include <sys/mount.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	char node[MAXPATHLEN];
	int ch;

	while ((ch = getopt(argc, argv, "o:")) != -1) {
		if (ch != 'o') {
			fprintf(stderr, "usage: mount_wsmfs [-o options] special node\n");
			return 64;
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 2) {
		fprintf(stderr, "usage: mount_wsmfs [-o options] special node\n");
		return 64;
	}
	if (realpath(argv[1], node) == NULL) {
		fprintf(stderr, "mount_wsmfs: %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (mount("wsmfs", node, MNT_RDONLY, NULL) != 0) {
		fprintf(stderr, "mount_wsmfs: mount on %s: %s\n", node, strerror(errno));
		return 1;
	}
	return 0;
}
