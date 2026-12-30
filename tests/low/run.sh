#!/bin/sh
# Starts a stand-in for Java (java.cpp) through wrap.sh, as Android starts the processes of the app.
# Usage: run.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd); low=$here/../../android/low; mkdir -p "$1"; cd "$1"
flags="-std=c++20 -O2 -Wall -Wextra -Werror"
${CXX:-clang++-20} $flags -shared -fPIC "$low/low.cpp" -o libmonarch-low.so
${CXX:-clang++-20} $flags "$here/java.cpp" -o java
cp "$low/wrap.sh" .
sh "$PWD/wrap.sh" ./java taken --application '--nice-name=org.projectmonarch.steam' WrapperInit 5 33
sh "$PWD/wrap.sh" ./java free --application '--nice-name=org.projectmonarch.steam:game' WrapperInit 5 33 'two words'
echo "low addresses: kept free of Java's objects, only in the process of a game"
