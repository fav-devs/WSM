#!/bin/zsh
# Runs inside the macOS runtime when an iOS Simulator window shows up. Makes each booted
# simulated device lighter, once per device: iOS' background indexing/analysis took most of the
# runtime's CPU. And gives each booted device the user's visual effects setting.
#
#   wsm-sim-tune.sh   -> "TUNED <udid>" per device tuned now, "GLASS <udid> full|reduced" per device
#                        whose transparency was changed now, "BOOTING" while a device is still starting
#
# Once per device (marker .wsm-tuned):
# - Reduce Motion
# - search indexing, photo/media analysis, Siri suggestions and Apple Intelligence off
#   (search inside the simulated device finds nothing; apps run as before)
# Whenever the device's .wsm-transparency marker differs from the setting (wsmg glass, the file
# ~/Library/Application Support/WSM/transparency: "reduced", or full, the default): Reduce
# Transparency and Increase Contrast's background contrast, on when reduced and off when full
# (Liquid Glass shows). Devices tuned before this setting existed have Reduce Transparency on and
# no marker, so they get the setting on their next run.
# Every run: Simulator windows without the device bezel (fewer pixels to draw and stream).
# Not the simulator's logging: CoreSimulator rewrites that setting at every boot and refuses to
# boot a device whose setting it can't write.
devices=~/Library/Developer/CoreSimulator/Devices
glass=full
[[ "$(sed -n '1{s/[[:space:]]//g;p;}' ~/Library/Application\ Support/WSM/transparency 2>/dev/null)" == reduced ]] && glass=reduced
flag=false
[[ $glass == reduced ]] && flag=true
defaults write com.apple.iphonesimulator ShowChrome -bool false
xcrun simctl list devices booted 2>/dev/null | sed -nE 's/.*\(([0-9A-F-]{36})\) \(Booted\).*/\1/p' | while read -r udid; do
    prefs="$devices/$udid/data/Library/Preferences"
    run() { xcrun simctl spawn "$udid" "$@" >/dev/null 2>&1; }
    if [[ ! -f "$prefs/.wsm-tuned" ]]; then
        run defaults write com.apple.Accessibility ReduceMotionEnabled -bool true
        for s in searchd mediaanalysisd mediaanalysisd.service photoanalysisd suggestd siriknowledged \
                 spotlightknowledged spotlightknowledged.updater biomesyncd knowledgeconstructiond \
                 intelligenceplatformd intelligencetasksd intelligenceflowd intelligencecontextd callintelligenced; do
            run launchctl disable "system/com.apple.$s"
            run launchctl bootout "system/com.apple.$s"
        done
        touch "$prefs/.wsm-tuned" && echo "TUNED $udid"
    fi
    if [[ "$(sed -n '1{s/[[:space:]]//g;p;}' "$prefs/.wsm-transparency" 2>/dev/null)" != "$glass" ]] &&
       run defaults write com.apple.Accessibility ReduceTransparencyEnabled -bool $flag &&
       run defaults write com.apple.Accessibility EnhancedBackgroundContrastEnabled -bool $flag; then
        { print -r -- "$glass" > "$prefs/.wsm-transparency"; } 2>/dev/null && echo "GLASS $udid $glass"
    fi
done
# A device still starting is tuned on a later run.
xcrun simctl list devices 2>/dev/null | grep -q "(Booting)" && echo "BOOTING"
exit 0
