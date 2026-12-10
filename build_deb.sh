#!/bin/bash

set -CEeuo pipefail

cd "$(dirname "$0")"

# Prep
sudo apt-get install -y debhelper devscripts dh-exec dkms dpkg

# Build dkms deb
dkms mkdeb --source-only
