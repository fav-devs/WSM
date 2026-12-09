cat > /tmp/m.c <<X
#include <sys/mount.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
int main(int c,char**v){ if(mount("wsmfs", v[1], MNT_RDONLY, NULL)){ printf("mount failed: %s\n", strerror(errno)); return 1;} printf("mounted\n"); return 0; }
X
clang -o /tmp/m /tmp/m.c && sudo -n mkdir -p /tmp/wsmmnt && sudo -n /tmp/m /tmp/wsmmnt
mount | grep wsmfs
echo "--- ls"; ls -la /tmp/wsmmnt; echo "--- cat"; cat /tmp/wsmmnt/hello.txt
echo "--- unmount"; sudo -n umount /tmp/wsmmnt && echo unmounted-ok
