#!/bin/sh
# Compatibility entry point.
exec sh "$(dirname "$0")/setup-dm.sh" gdm
