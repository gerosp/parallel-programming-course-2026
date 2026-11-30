#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p out
${CXX:-g++} -O2 -std=c++20 -pthread -Wall -Wextra -Isrc \
    src/stage1/stage1.cpp src/schedule.cpp -ltbb -o out/stage1
