# SPDX-License-Identifier: MIT
FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends gcc make libc6-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY Makefile ./
COPY include ./include
COPY src ./src
RUN make all

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends iproute2 && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/bin/group-plane /usr/local/bin/group-plane
COPY --from=build /src/bin/gpctl /usr/local/bin/gpctl
ENTRYPOINT ["/usr/local/bin/group-plane"]
