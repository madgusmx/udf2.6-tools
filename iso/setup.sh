#!/bin/sh
# setup.sh - the same as install.sh (the name the Windows side has: setup.exe):   sh setup.sh
exec sh "`dirname "$0"`/install.sh" "$@"
