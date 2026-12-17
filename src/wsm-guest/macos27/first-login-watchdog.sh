#!/bin/sh
# WSM first-login watchdog for macOS 27 (started at boot by com.wsm.firstlogin as root).
# Under Liberator's ARM->x86 translator the first-login work is very slow: end an IndexSettings or
# UserAccountUpdater that has been stuck for over 4 minutes, so loginwindow goes on to Finder and Dock.
i=0
# ps prints etime as [[dd-]hh:]mm:ss with zero-padded minutes ("04:12"), so count seconds.
secs() { echo "$1" | awk -F'[-:]' 'NF>=2{s=$NF+$(NF-1)*60; if(NF>=3)s+=$(NF-2)*3600; if(NF>=4)s+=$(NF-3)*86400; print s}'; }
old() { [ "$(secs "$1")" -ge 240 ] 2>/dev/null; }   # etime over 4 minutes
while [ $i -lt 360 ]; do
    if pgrep -x Finder >/dev/null 2>&1 && pgrep -x Dock >/dev/null 2>&1 && [ "$(stat -f %Su /dev/console)" = wsm ]; then break; fi
    for pid in $(pgrep -f SettingsUAUPlugin.bundle/Contents/Resources/IndexSettings) $(pgrep -x UserAccountUpdater); do
        et=$(ps -o etime= -p "$pid" | tr -d ' ')
        old "$et" && { echo "$(date) killing $pid ($et)"; kill "$pid"; }
    done
    i=$((i + 1)); sleep 5
done
# On the Metal path the panel can stay off after boot (reims-vgpu shows black while the display is
# powered down, and the GPU wrangler's wake doesn't relight it): cycle display sleep once.
sleep 20; pmset displaysleepnow; sleep 5; caffeinate -u -t 3
echo "$(date) desktop up or gave up (i=$i); display cycled"
