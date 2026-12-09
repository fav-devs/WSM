# Guest test body: WsmFsClient self-test against the in-memory fake host (no device needed).
M=/tmp/wf
S() { echo; echo "### $*"; }
S kext; kmutil showloaded 2>/dev/null | grep -i wsm; sysctl vfs.wsmfs.spin_us vfs.wsmfs.attr_ttl_ms
mkdir -p $M
S mount; sudo -n /tmp/mount_wsmfs -o fake,ro none $M; echo "mount rc=$?"; mount | grep wsmfs
S "ls -la root"; ls -la $M
S cat; cat $M/hello.txt
S "nested + dotdot"; ls -la $M/sub/a/b; ls $M/sub/a/b/../..; cat $M/sub/a/b/c.txt | wc -c
S "missing file (twice: 2nd from negative cache)"; stat $M/nope 2>&1; stat $M/nope 2>&1; sysctl vfs.wsmfs.v_neg_enter
S "readdir 3000"; ls $M/dir3000 | wc -l; ls $M/dir3000 | head -2; ls $M/dir3000 | tail -1
S "ls -l 3000 (cold, then warm)"; /usr/bin/time ls -l $M/dir3000 > /dev/null; /usr/bin/time ls -l $M/dir3000 > /dev/null
S "readdir+lstat rounds"; /tmp/wsmfs_check statdir $M/dir3000 3
S "pattern reads"; /tmp/wsmfs_check pattern $M/big.bin 3; /tmp/wsmfs_check pattern $M/big.bin 3 4096
/tmp/wsmfs_check pattern $M/big.bin 3 333333; /tmp/wsmfs_check pattern $M/sub/a/b/c.txt 8 7
/tmp/wsmfs_check pattern $M/dir3000/f00123 223; /tmp/wsmfs_check pattern $M/dir3000/f02999 3099 1
S "mmap (pagein)"; /tmp/wsmfs_check mmap $M/big.bin 3; /tmp/wsmfs_check mmap $M/dir3000/f00007 107
S "random-offset reads (dd)"; for o in 0 1 4095 1048575 1048576 67108863; do dd if=$M/big.bin bs=1 skip=$o count=1 2>/dev/null | od -An -tu1; done
S "smallread"; /tmp/wsmfs_check smallread $M/dir3000
S "parallel readers"; for i in 1 2 3 4; do /tmp/wsmfs_check pattern $M/big.bin 3 & done; ls -l $M/dir3000 >/dev/null & wait
S "find + du"; find $M | wc -l; du -sk $M
S "write must fail (RO)"; echo hi > $M/x 2>&1; mkdir $M/d 2>&1; rm $M/hello.txt 2>&1; touch $M/hello.txt 2>&1
S "df / statfs"; df -k $M
S "xattr"; xattr -l $M/hello.txt; echo "xattr rc=$?"
S "busy unmount must fail"; (cd $M/sub && sleep 4) & sleep 1; sudo -n umount $M; echo "umount-while-busy rc=$?"; wait
S stats; sysctl vfs.wsmfs | grep -v ": 0$"
S unmount; sudo -n umount $M; echo "umount rc=$?"
S "LRU trim + forget accounting (max_lru=200)"; sudo -n sysctl -w vfs.wsmfs.max_lru=200
sudo -n /tmp/mount_wsmfs -o fake,ro none $M && ls -l $M/dir3000 | wc -l && /tmp/wsmfs_check statdir $M/dir3000 1 && sysctl vfs.wsmfs.v_forgets
sudo -n umount $M; echo "umount rc=$?"; sudo -n sysctl -w vfs.wsmfs.max_lru=65536
S "unload refused while mounted? (mount, try unload, unmount)"; sudo -n /tmp/mount_wsmfs -o fake,ro none $M; sudo -n kmutil unload -b com.wsm.kext.WsmFsClient 2>&1 | tail -1; sudo -n umount $M
S log; log show --last 5m --predicate 'eventMessage CONTAINS "WsmFsClient"' 2>/dev/null | grep -v "^Timestamp" | sed -E 's/^.*WsmFsClient: //' | tail -40
echo SELFTEST-DONE
