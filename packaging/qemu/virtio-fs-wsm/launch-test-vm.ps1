$V = "C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\vms\wsm-default"
$Q = "C:\wsmq\cache\reims-ctl\qemu-build-windows-x86_64\qemu-system-x86_64.exe"
$Share = "C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\qemu\current\share"
$env:PATH = "C:\wsmq\msys64\clang64\bin;" + $env:PATH
$env:REIMS_VGPU_WINDOW = "0"
$a = @('-L',$Share,'-name','wsm-default','-machine','q35,memory-backend=ram,max-ram-below-4g=1G','-object','memory-backend-ram,id=ram,size=10240M,share=on','-accel','whpx','-m','10240M',
'-cpu','Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check',
'-smp','5,sockets=1,cores=5,threads=1','-global','ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off','-global','ICH9-LPC.disable_s3=1',
'-device','pcie-root-port,bus=pcie.0,addr=0x1,slot=1,speed=16,width=32','-device','isa-applesmc,osk=ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc',
'-drive',"if=pflash,format=raw,readonly=on,file=$V\OVMF_CODE.fd",'-drive',"if=pflash,format=raw,file=$V\OVMF_VARS.fd",'-smbios','type=2','-smbios','type=17,speed=2666,memory_type=26',
'-device','ich9-ahci,id=sata,addr=0x2','-drive',"id=opencore,if=none,format=qcow2,file=$V\opencore.qcow2",'-device','ide-hd,bus=sata.2,drive=opencore,bootindex=1',
'-drive',"id=disk,if=none,format=qcow2,file=$V\disk.qcow2",'-device','virtio-blk-pci,drive=disk,addr=0x6',
'-netdev','user,id=net0,ipv6=off,hostfwd=tcp:127.0.0.1:2222-:22','-device','virtio-net-pci,netdev=net0,id=net0,mac=52:54:00:30:70:2c,addr=0x3',
'-vga','none','-device',"reims-graphics-pci,id=gfx,bus=pcie.0,addr=0x4,romfile=C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\prebuilt\ReimsGraphics-4da5fbb5f7090a4f.rom",
'-device','qemu-xhci,id=xhci,addr=0x5,conditional-intr-mapping=on,p2=7,p3=7','-device','usb-kbd,id=kbd,bus=xhci.0','-device','usb-tablet,id=tablet,bus=xhci.0',
'-audiodev','dsound,id=snd0','-device','virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1','-device','virtio-sound-pci,id=audioin,audiodev=snd0,addr=0x8,streams=1,input-streams=1',
'-device','ich9-intel-hda,id=hda,addr=0x1b','-device','hda-output,bus=hda.0,audiodev=snd0','-display','none','-serial','none','-monitor','none',
'-qmp',"unix:$V\qmp.sock,server=on,wait=off",'-pidfile',"$V\qemu.pid",'-vnc','127.0.0.1:15,display=gfx','-set','drive.disk.detect-zeroes=on','-set','drive.disk.l2-cache-size=32M',
'-qmp',"unix:C:/Users/itztr/AppData/Local/Programs/WSM/runtime/reims-ctl/vms/wsm-default/wsm-in.sock,server=on,wait=off",
'-qmp',"unix:C:/Users/itztr/AppData/Local/Programs/WSM/runtime/reims-ctl/vms/wsm-default/wsm-cap.sock,server=on,wait=off",
'-chardev','socket,id=wsmfs0,host=127.0.0.1,port=17423,nodelay=on,reconnect-ms=1000','-device','virtio-fs-wsm-pci,chardev=wsmfs0,tag=com.apple.virtio-fs.automount,addr=0x9')
Start-Process -FilePath $Q -ArgumentList $a -RedirectStandardError C:\wsmq\qemu.err -RedirectStandardOutput C:\wsmq\qemu.out -WindowStyle Hidden
