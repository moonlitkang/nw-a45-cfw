#!/bin/sh
BBX=/xbin/busybox
export PATH=/xbin:/bin:/sbin:/usr/bin:/usr/sbin:/system/bin:/system/usr/bin:/system/vendor/sony/bin
export LD_LIBRARY_PATH=/system/lib:/system/vendor/sony/lib
# re-apply keep-awake wake lock if user enabled it (persists across reboot)
if [ -f /data/a40_web/keepawake ]; then
    echo a40_web_keepawake > /sys/power/wake_lock 2>/dev/null
fi
# if already listening and responding, skip
_ok=0
for _i in 1 2 3; do
    if $BBX wget -q -O /dev/null -T 2 "http://127.0.0.1:8080/cgi-bin/api.sh?cmd=keepawake_status" 2>/dev/null; then
        _ok=1
        break
    fi
    $BBX sleep 1
done
if [ "$_ok" = "1" ]; then
    exit 0
fi
if $BBX ps w | $BBX grep -v grep | $BBX grep -q 'busybox httpd'; then
    exit 0
fi
/system/etc/cfw_web/bin/busybox httpd -p 0.0.0.0:8080 -h /system/etc/cfw_web/www
exit 0
