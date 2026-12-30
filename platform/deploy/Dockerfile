# Build from the repository root (the platform imports common/slpgo):
#   docker build -f platform/deploy/Dockerfile .
FROM golang:1.24 AS build
WORKDIR /src
COPY common/slpgo common/slpgo
COPY platform platform
RUN cd platform && CGO_ENABLED=0 go build -o /out/ ./cmd/platform ./cmd/hq

FROM gcr.io/distroless/static-debian12
COPY --from=build /out/platform /platform
# Head office console: run with --entrypoint /hq
COPY --from=build /out/hq /hq
EXPOSE 8080
ENTRYPOINT ["/platform", "-http", ":8080", "-mqtt", "tcp://emqx:1883", "-locksim", ""]
