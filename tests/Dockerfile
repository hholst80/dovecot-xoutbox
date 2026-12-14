FROM debian:trixie-slim
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    gcc libc6-dev make dovecot-dev dovecot-imapd python3 postfix \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
COPY Makefile xoutbox.c ./
COPY tests/ tests/
ENV TEST_POSTFIX=1
CMD ["make", "test"]
