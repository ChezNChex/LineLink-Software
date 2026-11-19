# LineLink server: gateway and Grafana dashboard

Two containers:

- **gateway**: receives the signs' reports, stores them in SQLite, and hands
  settings and commands back to the signs. Also serves the control page.
- **grafana**: the dashboard, reading the same SQLite file.

```text
sign --LTE--> gateway :8080 --> linelink.db <-- grafana :3000 <-- you
                 ^                                   |
                 +------ control page (embedded) ----+
```

A sign cannot be reached from the internet; it calls in when it wakes up.
Settings and commands therefore take effect at the sign's next report:
normally one sleep period later (2 to 10 minutes during service, up to 6 hours
off hours), longer if "Report every N wake-ups" is above 1 or while the sign
is backing off after failed reports.

## Start

Needs Docker with Compose and a host the signs can reach over the internet.

```bash
cd server
```

```bash
cp .env.example .env
```

Edit `.env` and replace the three `change-me` values (`openssl rand -hex 24`
makes good ones). Then:

```bash
docker compose up -d --build
```

- Grafana: `http://<host>:3000`, user `admin`, password from `.env`. The
  "LineLink sign" dashboard is the home page. The password from `.env` is only
  applied the first time Grafana starts; change it in Grafana afterwards. The
  first start downloads the SQLite datasource plugin, so it needs internet.
- Gateway: `http://<host>:8080`. This port must be reachable from the
  internet: the signs connect from the mobile carrier's network, so it cannot
  be limited to known addresses. Check the first report with
  `docker compose logs gateway`.

The control panel at the bottom of the dashboard is the gateway's own page in
a frame. Two addresses have to match your setup:

- `GRAFANA_URL` in `.env`: the address your browser uses for Grafana. The
  control page only allows being embedded there.
- The gateway address inside the dashboard, `http://localhost:8080` by
  default. If your browser reaches the gateway elsewhere, replace it:

```bash
sed -i.bak 's#http://localhost:8080#https://gateway.example.org#g' grafana/dashboards/linelink.json
```

If Grafana is served over HTTPS the gateway address must be HTTPS too, or the
browser blocks the frame. It is fixed in the dashboard on purpose: a variable could be set through a
crafted link to show a fake page asking for the admin token.

## Connect a sign

In `idf.py menuconfig` under LineLink > Gateway:

| Setting | Value |
| --- | --- |
| Report to the LineLink gateway | on |
| Gateway host name or IP address | public address of this server |
| Gateway port | 8080 |
| Device id | a unique name such as `sign-01` |
| Device token | the token of that id, see below |

Every sign has its own token, derived from `LINELINK_DEVICE_TOKEN`:

```bash
docker compose exec gateway python3 gateway.py token sign-01
```

Without Docker, from the repository root:

```bash
LINELINK_DEVICE_TOKEN=<value from .env> python3 server/gateway/gateway.py token sign-01
```

Changing `LINELINK_DEVICE_TOKEN` invalidates the token of every sign already
flashed. The sign appears in the dashboard after its first report. At most 200 signs
can register (`LINELINK_MAX_DEVICES`).

## Try it without a sign

```bash
docker compose exec gateway python3 gateway.py token sim-01
```

```bash
python3 tools/simulate_sign.py --url http://localhost:8080 --token <token printed above>
```

## What the dashboard shows

- **Now**: how overdue the sign is, next bus, fetch success rate, estimated average
  current, signal, failures, supply voltage, whether PSM was granted, SD card
  state, firmware and settings version.
- **Power**: estimated current per wake-up, time awake versus sleep, where the
  awake time goes, supply voltage.
- **Connectivity and service**: signal, ETAs, failure counters, wake-up reasons.
- **Events and logs**: events reported by the sign and SD card log excerpts.
- **Fleet and remote management**: all signs, queued commands, and the control
  panel.

The current figures are **estimates, not measurements**. They combine measured
times (how long the sign was awake and asleep between reports, including
wake-ups that never managed to report) with three currents you enter at the
top of the dashboard: awake, asleep with the modem in power saving or the radio
off, and asleep while the modem stays registered without power saving. Measure
them once with a meter. The defaults are placeholders. The display is not
included. "Awake duty cycle" is the one power figure that needs no assumption.

No alert rules are provisioned. "Overdue by" turns red when a sign misses its
own planned check-in by 15 minutes; add a Grafana alert on that query if you
want to be notified.

## Remote management

From the control panel (or the API below, with the admin token):

- **Settings**: stop id, the three poll intervals and their ETA thresholds,
  service hours, Sunday service, off-hours check-in interval, radio-off
  threshold, report interval, log level, battery charge current, low-battery shutdown and resume
  voltages, GPS interval (0 = off, the default). Values are range checked on the
  gateway and again on the sign.
- **Fetch SD card log**: the sign uploads the last 4 KB of today's log file
  (or of the current cycle's log if the card is not working).
- **Reboot sign**: full restart including a modem reset.
- **Locate now (GPS)**: the sign takes one GPS fix at the end of its next
  wake-up and reports the position on the wake-up after that.
- **Stop charging**: the sign suspends the battery charger and keeps it
  suspended until "Resume charging" or a power cycle.
- **Resume charging / clear alarm**: clears a latched charger safety alarm
  (or a manual stop). The sign checks the limits again straight away. Find
  out why the alarm tripped first: the "Charger" panel and the `chg-alarm:`
  event name the limit.

A command shown as "acked" was received by the sign. For "Fetch SD card log"
check the uploaded log itself; the sign skips the upload when it is short of
time and reports a `logs-skipped` event. After changing the stop id the sign
shows the old stop's departures until its next poll.

The examples expect the admin token in your shell
(`export LINELINK_ADMIN_TOKEN=...`).

```bash
curl -X PUT http://localhost:8080/api/v1/devices/sign-01/config -H "Authorization: Bearer $LINELINK_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{"poll_far_s": 900}'
```

```bash
curl -X POST http://localhost:8080/api/v1/devices/sign-01/commands -H "Authorization: Bearer $LINELINK_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{"cmd": "logs"}'
```

| Method and path | Auth | Purpose |
| --- | --- | --- |
| `POST /api/v1/telemetry` | device token in body | report, answer carries settings and command |
| `POST /api/v1/log` | device token in body | log excerpt upload |
| `GET /api/v1/devices` | admin | list signs |
| `GET /api/v1/devices/<id>` | admin | one sign, settings, commands, events |
| `PUT /api/v1/devices/<id>/config` | admin | change settings (only the keys given) |
| `POST /api/v1/devices/<id>/commands` | admin | queue `reboot`, `logs`, `chg_stop`, `chg_resume` or `locate` |
| `GET /api/v1/devices/<id>/logs` | admin | uploaded log excerpts |
| `GET /admin` | none (asks for the admin token) | control page |
| `GET /healthz` | none | liveness |

## Security

- The gateway speaks plain HTTP. The device token and the admin token are sent
  unencrypted unless you put a TLS reverse proxy (Caddy, nginx, Traefik) in
  front of it. Do that before exposing the control page to the internet, or
  keep port 8080's management use to a VPN.
- For the signs, HTTPS needs a TLS profile provisioned in the modem
  (`WalterModem::tlsConfigProfile`) and "Modem TLS profile" set in menuconfig.
- Each sign has its own token. Someone who extracts it from a sign's flash,
  or reads it off the air when plain HTTP is used, can pretend to be that one
  sign: send false reports, read its settings, and swallow commands meant for
  it. They cannot touch other signs, change settings or queue commands; that
  needs the admin token. `LINELINK_DEVICE_TOKEN` itself never leaves the
  server.
- Settings never come from a sign. If the database is lost, signs keep the
  settings they have until you save new ones; the control panel shows defaults
  for such a sign until then.
- Each sign may send a burst of 20 requests, then one every 10 seconds
  (HTTP 429 beyond that), and keeps at most 50,000 reports, so a leaked sign
  token cannot fill the disk quickly or crowd out other signs.
- The gateway is a small single-process server. It limits open connections to
  256 and gives a client 10 seconds to send a request, but it has no per-IP
  limits: an attacker with many connections can still make it unavailable. Put a reverse proxy in front
  of it for TLS, connection limits and rate limiting before exposing it
  widely.
- Avoid settings that make a sign check in less than once a day (a large
  "Report every N wake-ups" with long poll intervals): commands expire after
  24 hours.
- A sign applies only range-checked settings and five commands (`reboot`,
  `logs`, `chg_stop`, `chg_resume`, `locate`), so a compromised gateway cannot do more
  than those. The charge current it can set is capped in the firmware
  (2.5 A, or lower with `LINELINK_CHARGER_MAX_MA`); it can clear a charger
  alarm, after which the sign re-checks the limits itself.
- Grafana runs with HTML sanitising off so the control page can be embedded.
  Only give dashboard edit rights to people you trust.

## Data

SQLite database in the `linelink-data` volume, 90 days of history by default
(`LINELINK_RETENTION_DAYS`). Back it up with:

```bash
docker compose exec gateway python3 -c "import sqlite3; sqlite3.connect('/data/linelink.db').backup(sqlite3.connect('/data/backup.db'))"
```
