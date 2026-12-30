#!/system/bin/sh
# Android starts the processes of a debuggable app through this file
# (https://developer.android.com/ndk/guides/wrap-script). See low.cpp for the reason.
case "$*" in
  *:game*) LD_PRELOAD=${0%/*}/libmonarch-low.so; export LD_PRELOAD;;
esac
exec "$@"
