# SPDX-License-Identifier: MIT
FROM registry.access.redhat.com/ubi9/ubi-minimal AS build
RUN microdnf install -y gcc make glibc-devel openssl-devel && microdnf clean all
WORKDIR /src
COPY Makefile ./
COPY include ./include
COPY src ./src
COPY tests/mcast_dummy_driver.c ./tests/mcast_dummy_driver.c
RUN make all

FROM registry.access.redhat.com/ubi9/ubi-minimal
RUN microdnf install -y iproute sed openssl-libs && microdnf clean all
COPY --from=build /src/bin/group-plane /usr/local/bin/group-plane
COPY --from=build /src/bin/gpctl /usr/local/bin/gpctl
COPY --from=build /src/bin/mcast-dummy-driver /usr/local/bin/mcast-dummy-driver
COPY --from=build /src/bin/gp-igmp /usr/local/bin/gp-igmp
COPY --from=build /src/bin/gp-inject /usr/local/bin/gp-inject
ENTRYPOINT ["/usr/local/bin/group-plane"]
