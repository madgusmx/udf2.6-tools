# win-lib.sh - Helpers for the Windows test VM scripts (sourced, not run).
#   WIN must hold the ssh target (User@host).

wsh() { ssh -o BatchMode=yes "$WIN" "$@"; }

# wsh_ps FILE ARGS...: run a local PowerShell script on Windows.
# It travels as base64 and is stored with a UTF-8 BOM, because Windows
# PowerShell 5.1 would otherwise read it (and its non-ASCII file names) in
# the OEM code page. Output comes back as UTF-8 without CRs.
wsh_ps() {
    local file="$1"; shift
    local b64
    b64=$( { printf '\xef\xbb\xbf'; cat "$file"; } | base64 -w0)
    wsh "\$f = \"\$env:TEMP\\$(basename "$file")\"; [IO.File]::WriteAllBytes(\$f, [Convert]::FromBase64String('$b64')); powershell -NoProfile -ExecutionPolicy Bypass -File \$f $*" | tr -d '\r'
}
