# musl reads only $TZ: take it from /etc/TZ (set at boot from Symbian, or by the user)
[ -z "$TZ" ] && [ -s /etc/TZ ] && export TZ="$(cat /etc/TZ)"
