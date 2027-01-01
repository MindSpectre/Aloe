# Fedora 44. Refresh the digest together with the tool versions in install-linux.sh.
FROM registry.fedoraproject.org/fedora:44@sha256:0bcd9520960a6117fc458a2669c4ce40df328334edb48fa8d1b3e98510b2a24c

ENV VCPKG_ROOT=/opt/vcpkg \
    VCPKG_DISABLE_METRICS=1 \
    VCPKG_DEFAULT_TRIPLET=x64-linux

COPY scripts/install-linux.sh /tmp/install-linux.sh
RUN dnf config-manager setopt fedora-cisco-openh264.enabled=0 && \
    bash /tmp/install-linux.sh --deps-only && dnf clean all

# Use the same Git snapshot for the tool and the built-in registry as CMake.
COPY vcpkg.json /tmp/vcpkg.json
RUN revision=$(python3 -c 'import json; print(json.load(open("/tmp/vcpkg.json"))["builtin-baseline"])') && \
    git clone --no-checkout https://github.com/microsoft/vcpkg "$VCPKG_ROOT" && \
    cd "$VCPKG_ROOT" && git checkout --detach "$revision" && \
    ./bootstrap-vcpkg.sh -disableMetrics

WORKDIR /workspace
ENV PATH="$VCPKG_ROOT:$PATH"
