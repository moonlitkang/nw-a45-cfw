#!/bin/sh
BBX=/xbin/busybox
export PATH=/xbin:/bin:/sbin:/usr/bin:/usr/sbin:/system/bin:/system/usr/bin:/system/vendor/sony/bin
export LD_LIBRARY_PATH=/system/lib:/system/vendor/sony/lib
# re-apply keep-awake wake lock if user enabled it (persists across reboot)
if [ -f /data/a40_web/keepawake ]; then
    echo a40_web_keepawake > /sys/power/wake_lock 2>/dev/null
fi
# if already listening and responding, skip
if $BBX wget -q -O /dev/null "http://127.0.0.1:8080/cgi-bin/api.sh?action=status" 2>/dev/null; then
    exit 0
fi
/system/etc/cfw_web/bin/busybox httpd -p 0.0.0.0:8080 -h /system/etc/cfw_web/www
exit 0
