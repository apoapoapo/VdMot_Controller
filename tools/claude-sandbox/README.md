# Claude sandbox for remote diagnosis

A Docker container with Claude Code that can reach **one** device in the
local network – the VdMot controller – and the internet, nothing else in
the LAN. Claude can then read the state, run valve tests, record runs and
download the recordings itself.

## Setup

1. Configure the controller address and the web login:
   ```sh
   cp .env.example .env
   ```
   Edit `.env`: `CONTROLLER_IP`, `VDMOT_USER`, `VDMOT_PASSWORD`.

2. Build and log in to Claude once (interactive):
   ```sh
   docker compose build
   docker compose run --rm claude claude
   ```
   Log in with `/login`, then leave with `/exit`. The login is kept in the
   volume `claude-home`.

3. Start it with Remote Control:
   ```sh
   docker compose up -d
   docker compose logs -f claude
   ```
   The session then shows up in the Claude app (Claude Code), where you
   can talk to it. Files written by Claude end up in `./work`.

Check that only the controller is reachable:
```sh
docker compose exec claude vdm GET /api/health        # ok
docker compose exec claude curl -sS -m 5 http://192.168.1.1/   # refused
```

## How the restriction works

`entrypoint.sh` runs as root with `NET_ADMIN` and sets `iptables` rules
for outgoing traffic: loopback, DNS and TCP port 80 of `CONTROLLER_IP`
are allowed, all private ranges (10/8, 172.16/12, 192.168/16,
169.254/16, 100.64/10, IPv6 ULA and link-local) are rejected, the rest
(internet) is allowed. Then it starts Claude as the user `node` with all
capabilities dropped, so the rules cannot be changed from inside.

The web password is in the container's environment; Claude uses it
through the `vdm` helper. To revoke the access, stop the container and
change the web password of the controller.

The rules for Claude are in `work/CLAUDE.md` (copied from
`work-CLAUDE.md` on the first start, edit as you like).
