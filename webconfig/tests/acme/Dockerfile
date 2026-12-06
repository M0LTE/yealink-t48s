# SPDX-License-Identifier: AGPL-3.0-or-later
# The end-to-end ACME test's container (run.sh, docs/web.md#https): a real ACME CA that issues
# ML-DSA certificates, and t48-web built for the PC beside it. The CA is step-ca built from
# source, unchanged, at a commit with ML-DSA support (none of its releases had it in December
# 2026); its root (ML-DSA-87) and intermediate (ML-DSA-65) are made with OpenSSL at run time.
FROM golang:1.27-trixie AS ca
ARG STEP_CA_COMMIT=0626075584ac8cd560bcbe542fa46135ccc18b7e
RUN git clone -q https://github.com/smallstep/certificates /src && cd /src && git checkout -q "$STEP_CA_COMMIT" && \
    CGO_ENABLED=0 go build -o /step-ca ./cmd/step-ca

FROM debian:trixie
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
        gcc libc6-dev make pkg-config libssl-dev openssl python3 curl ca-certificates iproute2 >/dev/null && \
    rm -rf /var/lib/apt/lists/*
COPY --from=ca /step-ca /usr/local/bin/step-ca
