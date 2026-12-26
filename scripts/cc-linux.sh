#!/bin/sh
# Blood manifests refuse system include paths, so add them here through BLOOD_CC.
# shellcheck disable=SC2046
exec clang $(pkg-config --cflags-only-I libpipewire-0.3 gio-unix-2.0) "$@"
