# HTTPS/WSS relay

One relay process connects one Curio. Up to four Collectors and the normal management Web interface share `https://IP:10888/`. An IP address is sufficient; domains and subdomains are optional. Run another process on another port for another Curio. The relay operator is trusted with requests, tokens and configuration.

## Server

Build with `make relay`; the default listen port is 10888. Replace `192.0.2.10` below with the server's reachable IP; allow inbound TCP port 10888:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
  -keyout server.key -out server.crt -subj '/CN=192.0.2.10' \
  -addext 'subjectAltName=IP:192.0.2.10'
openssl rand -hex 32 > relay-token.txt
./build/curio-relay -listen :10888 -cert server.crt -key server.key -token-file relay-token.txt
```

You can also use your own certificate and key.

## Curio

In the normal Web **Device** tab, fill in the optional relay address and token, save and restart. Use the contents of `relay-token.txt`, not the filename. The equivalent addition to the full device YAML is:

```yaml
network:
  wifi:
    - ssid: YourWiFi
      password: YourPassword
  relay:
    url: wss://192.0.2.10:10888/relay
    token: REPLACE_WITH_RELAY_TOKEN
    verify_tls: false
```

The address accepts an IP or hostname (up to 255 bytes). Tokens use 16–128 printable ASCII characters without spaces. `verify_tls` defaults to `false` for self-signed certificates; `true` verifies against the device's public CA bundle and enables network time synchronization. Clear the address, save and restart to disable the relay. Local access remains available. The temporary Setup AP is never exposed through the relay.

## Web and Collectors

Open `https://192.0.2.10:10888/` and log in with Curio's existing management token. With a self-signed certificate, accept it in the browser or install it as trusted. The relay serves a small login form and uses a secure Cookie to authenticate all management pages and API requests before forwarding them. The full Web interface comes from Curio, including configuration import/export, certificate download and token management. Log out using the Web interface.

Curio synchronizes both access tokens over its authenticated WSS connection. Changing the management token requires a new login, including in the browser making the change. Collector access is limited to snapshot uploads. Direct Curio access uses the same Cookie login. Both builds embed the same login form; the relay does not store accounts or a separate copy of the management Web interface.

Each Collector changes its endpoint to the same HTTPS root and keeps its existing Collector token and sources:

```yaml
endpoint: https://192.0.2.10:10888
token_file: token.txt
ca: server.crt
sources:
  system.cpu:
    module: cpu
```

`token.txt` contains Curio's `access.collector_token`; `server.crt` is the relay server certificate. `ca` enables Collector verification. It can be omitted to use the Collector's default of no certificate verification. The relay validates the Collector Bearer token before forwarding an upload. The relay token is only for Curio's WSS connection.

## Concurrency and recovery

One WSS connection carries requests with IDs and matches replies independently. Curio uses one management worker and two upload workers, with separate bounded queues. The relay admits up to five management requests and six uploads, so uploads cannot occupy the management slots. They still share the device's network, CPU and application state lock.

Client cancellation or a request timeout removes that request's waiter; late replies are discarded. A broken WSS connection fails its pending requests. Curio discards queued work, finishes running work and destroys the old connection before reconnecting and synchronizing tokens. Reconnection preserves browser login when the management token is unchanged; Collectors resume on their next publishing cycle.

Device unavailability or a full queue returns 503; forwarding timeouts return 504. Requests are never replayed automatically. If a configuration change loses its reply, reload the configuration to check whether it took effect before trying again.
