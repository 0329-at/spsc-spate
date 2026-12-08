#!/usr/bin/env bash
# 在容器内准备验证环境：g++-14（c++23）、GoogleTest、TLA+ 工具用的 JRE。
set -x
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq g++-14 libgtest-dev default-jre-headless curl ca-certificates >/tmp/apt.log 2>&1
echo "apt_rc=$?"
tail -3 /tmp/apt.log
echo "--- versions ---"
g++-14 --version | head -1
ls -l /usr/lib/x86_64-linux-gnu/libgtest*.a 2>/dev/null || find / -name 'libgtest.a' -not -path '*/proc/*' 2>/dev/null | head -3
java -version 2>&1 | head -1
