#!/bin/zsh
# Runs inside the macOS runtime. Writes the largest available icon of every installed app (and
# optionally the built-in apps) as <bundle id>.png into one folder, up to 1024x1024. The host
# downscales these into multi-resolution .ico files (wsm_icon_regen / app import), so Windows
# shows crisp icons instead of a 256 px bitmap it scales itself.
#
#   wsm-icon-masters.sh <out dir> [app path ...]      (default: every app in /Applications and the built-in macOS apps)
setopt NULL_GLOB
out="${1:?out dir}"; shift
mkdir -p "$out"
typeset -a apps
if (( $# )); then apps=("$@"); else apps=(/Applications/*.app /Applications/*/*.app /System/Applications/*.app /System/Applications/Utilities/*.app /System/Library/CoreServices/Finder.app); fi

width() { /usr/bin/sips -g pixelWidth "$1" 2>/dev/null | awk '/pixelWidth/ {print $2}'; }

for a in $apps; do
    plist="$a/Contents/Info.plist"
    [[ -f "$plist" ]] || continue
    id=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$plist" 2>/dev/null) || continue
    [[ -n "$id" ]] || continue
    png="$out/$id.png"
    rm -f "$png"
    iconfile=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIconFile' "$plist" 2>/dev/null)
    [[ -n "$iconfile" && "$iconfile" != *.icns ]] && iconfile="$iconfile.icns"
    # sips converts the .icns' largest representation (1024 / 512@2x when the app ships them).
    [[ -n "$iconfile" && -f "$a/Contents/Resources/$iconfile" ]] && \
        /usr/bin/sips -s format png "$a/Contents/Resources/$iconfile" --out "$png" >/dev/null 2>&1
    w=0; [[ -s "$png" ]] && w=$(width "$png")
    if (( w < 512 )); then
        # Asset-catalog icons (or only small .icns reps): let AppKit render the best representation at 1024.
        tmp="$out/.$id.appkit.png"
        osascript -l JavaScript - "${a:A}" "$tmp" >/dev/null 2>&1 <<'JXA' &
ObjC.import('AppKit');
function run(argv) {
  var img = $.NSWorkspace.sharedWorkspace.iconForFile(argv[0]);
  img.setSize($.NSMakeSize(1024, 1024));
  var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
    null, 1024, 1024, 8, 4, true, false, "NSCalibratedRGBColorSpace", 0, 0);
  $.NSGraphicsContext.saveGraphicsState;
  $.NSGraphicsContext.setCurrentContext($.NSGraphicsContext.graphicsContextWithBitmapImageRep(rep));
  img.drawInRectFromRectOperationFraction($.NSMakeRect(0, 0, 1024, 1024), $.NSZeroRect, 2, 1.0);
  $.NSGraphicsContext.restoreGraphicsState;
  rep.representationUsingTypeProperties(4, $()).writeToFileAtomically(argv[1], true);
}
JXA
        pid=$!
        ( sleep 30; kill "$pid" 2>/dev/null ) </dev/null >/dev/null 2>&1 &
        wd=$!
        wait "$pid" 2>/dev/null
        kill "$wd" 2>/dev/null; wait "$wd" 2>/dev/null
        if [[ -s "$tmp" ]]; then
            w2=$(width "$tmp")
            # Keep whichever is bigger; the .icns one wins ties (it is the app's own artwork).
            if (( w2 > w )); then mv -f "$tmp" "$png"; else rm -f "$tmp"; fi
        fi
    fi
    [[ -s "$png" ]] && printf 'MASTER %s\t%s\n' "$id" "$(width "$png")"
done
