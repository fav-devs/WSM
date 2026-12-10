# Disposable dev VM for kext experiments (docs/handoff-native-fs-kext.md section 7).
#   .\devvm.ps1 -Setup            : (real VM must be stopped) overlay disk on top of disk.qcow2 + copies of opencore.qcow2 / OVMF_VARS.fd
#   .\devvm.ps1 [-Qemu path] [-Extra '-device ...'] : start the dev VM (ssh 127.0.0.1:2223, VNC :16, own QMP sockets)
#   .\devvm.ps1 -Discard          : delete the overlay and copies (do this after the real VM has run again)
# The real disk.qcow2 is only ever READ (backing file). Never run this and the real VM at the same time.
param([switch]$Setup, [switch]$Discard, [string]$Qemu = "C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\qemu\current\bin\qemu-system-x86_64.exe", [string[]]$Extra = @(), [string]$Dev = "C:\wsmq\dev")
$V = "C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\vms\wsm-default"
if ($env:DEVVM_EXTRA) { $Extra = $env:DEVVM_EXTRA -split ";" }   # from Git Bash: DEVVM_EXTRA="-device;wsm-fs-pci,..." (pwsh -File mangles leading-dash array items)
if ($env:DEVVM_QEMU) { $Qemu = $env:DEVVM_QEMU }
$Img = "C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\qemu\current\bin\qemu-img.exe"
$Share = "C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\qemu\current\share"
if ($Discard) { Remove-Item "$Dev\dev.qcow2","$Dev\oc-dev.qcow2","$Dev\OVMF_VARS-dev.fd" -Force -ErrorAction SilentlyContinue; "discarded"; return }
if ($Setup) {
    if (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue) { throw "a QEMU is running: stop the real VM first (POST /api/vm/stop)" }
    New-Item -ItemType Directory -Force $Dev | Out-Null
    & $Img create -f qcow2 -b "$V\disk.qcow2" -F qcow2 "$Dev\dev.qcow2"
    Copy-Item "$V\opencore.qcow2" "$Dev\oc-dev.qcow2" -Force
    Copy-Item "$V\OVMF_VARS.fd" "$Dev\OVMF_VARS-dev.fd" -Force
    "setup done"; return
}
$env:PATH = "C:\wsmq\msys64\clang64\bin;" + $env:PATH
$env:REIMS_VGPU_WINDOW = "0"
$a = @('-L',$Share,'-name','wsm-dev','-machine','q35,memory-backend=ram,max-ram-below-4g=1G','-object','memory-backend-ram,id=ram,size=6144M,share=on','-accel','whpx','-m','6144M',
'-cpu','Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check',
'-smp','4,sockets=1,cores=4,threads=1','-global','ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off','-global','ICH9-LPC.disable_s3=1',
'-device','pcie-root-port,bus=pcie.0,addr=0x1,slot=1,speed=16,width=32','-device','isa-applesmc,osk=ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc',
'-drive',"if=pflash,format=raw,readonly=on,file=$V\OVMF_CODE.fd",'-drive',"if=pflash,format=raw,file=$Dev\OVMF_VARS-dev.fd",'-smbios','type=2','-smbios','type=17,speed=2666,memory_type=26',
'-device','ich9-ahci,id=sata,addr=0x2','-drive',"id=opencore,if=none,format=qcow2,file=$Dev\oc-dev.qcow2",'-device','ide-hd,bus=sata.2,drive=opencore,bootindex=1',
'-drive',"id=disk,if=none,format=qcow2,file=$Dev\dev.qcow2",'-device','virtio-blk-pci,drive=disk,addr=0x6',
'-netdev','user,id=net0,ipv6=off,hostfwd=tcp:127.0.0.1:2223-:22','-device','virtio-net-pci,netdev=net0,id=net0,mac=52:54:00:30:70:2d,addr=0x3',
'-vga','none','-device',"reims-graphics-pci,id=gfx,bus=pcie.0,addr=0x4,romfile=C:\Users\itztr\AppData\Local\Programs\WSM\runtime\reims-ctl\prebuilt\ReimsGraphics-4da5fbb5f7090a4f.rom",
'-device','qemu-xhci,id=xhci,addr=0x5,conditional-intr-mapping=on,p2=7,p3=7','-device','usb-kbd,id=kbd,bus=xhci.0','-device','usb-tablet,id=tablet,bus=xhci.0',
'-display','none','-serial',"file:$Dev\serial.log",'-monitor','none',
'-qmp',"unix:$Dev\qmp-dev.sock,server=on,wait=off",'-pidfile',"$Dev\qemu-dev.pid",'-vnc','127.0.0.1:16,display=gfx','-set','drive.disk.detect-zeroes=on') + $Extra
Start-Process -FilePath $Qemu -ArgumentList $a -RedirectStandardError "$Dev\qemu.err" -RedirectStandardOutput "$Dev\qemu.out" -WindowStyle Hidden
