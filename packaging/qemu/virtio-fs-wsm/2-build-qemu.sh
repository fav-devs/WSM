set -e
export HOME=/c/wsmq/home; mkdir -p $HOME
export CARGO_HOME=/c/wsmq/cargo RUSTUP_HOME=/c/wsmq/rustup CARGO_INSTALL_ROOT=/c/wsmq/ctlroot
export XDG_DATA_HOME=/c/wsmq/data XDG_CACHE_HOME=/c/wsmq/cache CARGO_TARGET_DIR=/c/wsmq/target
export REIMS_INSTALL_SKIP_HOST_CHECKS=1
export USERPROFILE='C:wsmqhome'
cd /c/wsmq/reims-vgpu
bash scripts/install-ctl.sh --yes
echo BUILD-FINISHED
