# SPDX-License-Identifier: MIT
FROM registry.access.redhat.com/ubi9/ubi-minimal AS build
RUN microdnf install -y gcc make glibc-devel && microdnf clean all
WORKDIR /src
COPY Makefile ./
COPY include ./include
COPY src ./src
RUN make all

FROM registry.access.redhat.com/ubi9/ubi-minimal
RUN microdnf install -y iproute sed && microdnf clean all
COPY --from=build /src/bin/group-plane /usr/local/bin/group-plane
COPY --from=build /src/bin/gpctl /usr/local/bin/gpctl
ENTRYPOINT ["/usr/local/bin/group-plane"]
