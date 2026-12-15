#!/bin/zsh
# Runs inside the macOS runtime. Renders the icons of the apps that ship with macOS (Finder,
# System Settings, Calculator, ...) as 512x512 PNGs named <bundle id>.png and packs them into
# one tar for WSM's "System Apps" folder, which otherwise showed letters until an app was opened
# once (#141). Apple's own apps keep their icons in asset catalogs, so AppKit draws them.
#
#   wsm-system-icons.sh <out.tar>
setopt NULL_GLOB
out="${1:-$HOME/Library/Caches/WSM/system-icons.tar}"
dir=$(mktemp -d /tmp/wsm-icons.XXXXXX)
trap 'rm -rf "$dir"' EXIT
typeset -a apps
apps=(/System/Library/CoreServices/Finder.app /Applications/Safari.app /System/Applications/*.app /System/Applications/Utilities/*.app)
(( ${#apps} )) || exit 1
osascript -l JavaScript - "$dir" "${apps[@]}" >/dev/null 2>&1 <<'JXA' &
ObjC.import('AppKit');
function run(argv) {
  var dir = argv[0];
  for (var i = 1; i < argv.length; i++) {
    try {
      var bundle = $.NSBundle.bundleWithPath(argv[i]);
      if (!bundle || bundle.isNil()) continue;
      var id = ObjC.unwrap(bundle.bundleIdentifier);
      if (!id) continue;
      var img = $.NSWorkspace.sharedWorkspace.iconForFile(argv[i]);
      img.setSize($.NSMakeSize(512, 512));
      var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
        null, 512, 512, 8, 4, true, false, "NSCalibratedRGBColorSpace", 0, 0);
      $.NSGraphicsContext.saveGraphicsState;
      $.NSGraphicsContext.setCurrentContext($.NSGraphicsContext.graphicsContextWithBitmapImageRep(rep));
      img.drawInRectFromRectOperationFraction($.NSMakeRect(0, 0, 512, 512), $.NSZeroRect, 2, 1.0);
      $.NSGraphicsContext.restoreGraphicsState;
      rep.representationUsingTypeProperties(4, $()).writeToFileAtomically(dir + "/" + id + ".png", true);
    } catch (e) {}
  }
}
JXA
# AppKit may hang right after login; never let this block anything else.
pid=$!
# Output to nowhere: a sleep left holding stdout keeps the SSH session open until it ends.
( sleep 600; kill "$pid" 2>/dev/null ) </dev/null >/dev/null 2>&1 &
watchdog=$!
wait "$pid" 2>/dev/null
kill "$watchdog" 2>/dev/null; wait "$watchdog" 2>/dev/null
set -- "$dir"/*.png
(( $# )) || exit 1
mkdir -p "${out:h}"
tar -cf "$out" -C "$dir" . && echo "ICONS $# ${#apps}"
