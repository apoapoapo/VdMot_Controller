# Claude Code in a container that can reach exactly one VdMot controller
# in the local network (and the internet), for remote diagnosis.
# See README.md.
FROM node:22-bookworm-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates curl jq iptables python3 git less procps \
    && rm -rf /var/lib/apt/lists/*

RUN npm install -g @anthropic-ai/claude-code

COPY entrypoint.sh /usr/local/bin/entrypoint.sh
COPY vdm /usr/local/bin/vdm
COPY work-CLAUDE.md /opt/vdmot/CLAUDE.md
RUN chmod 755 /usr/local/bin/entrypoint.sh /usr/local/bin/vdm

WORKDIR /work
ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
CMD ["claude", "remote-control"]
