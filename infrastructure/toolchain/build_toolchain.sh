#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
docker build -t aloe_toolchain -f infrastructure/toolchain/Dockerfile .
