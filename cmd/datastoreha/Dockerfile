# syntax=docker/dockerfile:1
# Multi-arch image for hanzo-datastore-ha (unified Quasar HA supervisor + Pure-PQ ZAP gateway).
FROM --platform=$BUILDPLATFORM golang:1.27.1-alpine AS builder

ARG TARGETOS=linux
ARG TARGETARCH=amd64

ENV GOPROXY=https://proxy.golang.org,direct
RUN apk add --no-cache ca-certificates git

WORKDIR /src
COPY go.mod go.sum ./
RUN --mount=type=secret,id=gh_token \
    if [ -s /run/secrets/gh_token ]; then \
      export GIT_CONFIG_COUNT=1 \
             GIT_CONFIG_KEY_0="url.https://x-access-token:$(cat /run/secrets/gh_token)@github.com/.insteadOf" \
             GIT_CONFIG_VALUE_0="https://github.com/"; \
    fi; \
    go mod download

COPY . ./
RUN CGO_ENABLED=0 GOOS=${TARGETOS} GOARCH=${TARGETARCH} \
    go build -trimpath -ldflags="-s -w" -o /out/hanzo-datastore-ha .

FROM scratch

LABEL org.opencontainers.image.source="https://github.com/hanzoai/datastore"
LABEL org.opencontainers.image.description="Hanzo Datastore Quasar HA supervisor & Pure-PQ ZAP gateway"
LABEL org.opencontainers.image.vendor="Hanzo AI"

COPY --from=builder /etc/ssl/certs/ca-certificates.crt /etc/ssl/certs/ca-certificates.crt
COPY --from=builder /out/hanzo-datastore-ha /usr/local/bin/hanzo-datastore-ha

USER 1000:1000
EXPOSE 8008 9996
ENTRYPOINT ["/usr/local/bin/hanzo-datastore-ha"]
