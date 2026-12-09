export HOME=/c/wsmq/home CARGO_HOME=/c/wsmq/cargo RUSTUP_HOME=/c/wsmq/rustup PATH=/c/wsmq/cargo/bin:$PATH
cd /c/wsmq/cache/reims-ctl/qemu-build-windows-x86_64 && ninja 2>&1 | grep -E "error|FAILED|warning: .*wsm-pci|ninja:|^\[[0-9]+/[0-9]+\] Linking" | cut -c1-250 | head -${1:-30}
