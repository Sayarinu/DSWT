# Retail cartridge DNS and legacy TLS

Unmodified Gen IV and Gen V games reach DSWT with only a DNS setting because
their login trusts Nintendo's certificates. DSWT follows the documented
[nds-constraint](https://github.com/KaeruTeam/nds-constraint) method: a leaf
certificate for the retail hostnames is signed by a Wii NWC client certificate
that the DS accepts as an intermediate.

The Wii key is a shared Nintendo credential, not a console-unique secret. It is
never stored in this repository, an image, a log or a release. The server keeps
it as `secrets/wii-nwc.key`, readable only by the deployment user and group. The
running adapter receives only the leaf key and the served chain.

## Addresses and ports

Retail DNS answers every supported GameSpy and HTTPS hostname with the floating
IPv4 (`DSWT_RETAIL_IPV4`). The primary IPv4 stays unmodified for patched ROMs and
Wonder Trade.

| Address | Port | Service |
| --- | --- | --- |
| floating IPv4 | TCP/UDP 53 | `dswt-dns` |
| floating IPv4 | TCP 443 | `legacy-tls` (SSLv3/RC4) |
| all IPv4 | TCP 80 | `legacy-tls` plain HTTP |
| all IPv4 | TCP 29900, 29901, 28910; UDP 27900, 27901 | WFC, match |
| primary IPv4 | TCP 443 | patched Wonder Trade |

Apply the floating address to the interface before publishing it. Run this on
the VPS over the tailnet, as Hetzner documents for netplan:

```sh
sudo tee /etc/netplan/60-dswt-retail-ip.yaml >/dev/null <<'EOF'
network:
  version: 2
  renderer: networkd
  ethernets:
    eth0:
      addresses:
        - 203.0.113.10/32
EOF
sudo netplan apply
```

Read the value with `python3 deploy/dswt.py terraform output retail_ipv4` and
store it as the GitHub production secret `DSWT_RETAIL_IPV4`, or in the ignored
`.env` for a manual deploy.

The VPS has no public SSH rule. Run the commands below from a machine on the
tailnet and pass `--ssh-host` (or set `DSWT_SSH_HOST`) to the server's MagicDNS
name or `100.x` address. The host key is still checked against the public IPv4
recorded in `DSWT_KNOWN_HOSTS`.

## Install or replace the credentials

Generate a 1024-bit leaf key (the DS cannot use a larger one comfortably):

```sh
umask 077
openssl genrsa -out server.key 1024
```

Obtain the Wii NWC client certificate and its private key from your own console
or the public certificate archive referenced by the nds-constraint guide. Keep
both outside this checkout. Then install them through SSH; the command sends the
private keys only over stdin, never in process arguments:

```sh
DSWT_SSH_HOST=dswt-server.example.ts.net python3 deploy/dswt.py retail-keys \
  --server-key server.key \
  --wii-key WII_NWC_1_KEY.pem \
  --wii-certificate WII_NWC_1_CERT.pem \
  --ssh-key ~/.ssh/dswt \
  --known-hosts ~/.ssh/known_hosts
```

This writes four files under `/opt/dswt/secrets` with owner/group-only modes:

| File | Contents | Mounted into |
| --- | --- | --- |
| `wii-nwc.key` | Wii signing key | nowhere |
| `wii-nwc.crt` | Wii client certificate | nowhere |
| `retail-key.pem` | leaf private key | `legacy-tls` |
| `retail-chain.pem` | leaf certificate followed by the Wii certificate | `legacy-tls` |

The leaf uses `CN=*.*.*` because the NTR SDK checks the common name before SANs,
plus explicit SANs for `nas.nintendowifi.net` and
`pkvldtprod.nintendo.co.jp`. The command parses every file, compares each
private key with its certificate, checks both names, and verifies that the
second certificate in the chain is the installed Wii certificate.

Replacing the leaf key or the Wii certificate is the same command with a new
file. It replaces the files atomically; the next deploy restarts the adapter.
Routine CI deploys do not receive the Wii key. They fail verification if the
four files are absent or do not match.

To remove the feature, stop `legacy-tls` and `dns`, delete the four files, and
remove `DSWT_RETAIL_IPV4` from the deploy environment. Removing only the key
files is enough to make the adapter fail closed; it will not start without them.
Do not remove the primary IPv4, which patched ROMs use.

## Check a deployment

```sh
python3 deploy/probe_game_ports.py dswt.sayarin.xyz --retail-host "$DSWT_RETAIL_IPV4"
```

This checks DNS over UDP and TCP, NXDOMAIN inside the retail zones, REFUSED
outside them, the retail connection test, and the existing game ports. It does
not prove that a DS accepts the certificate chain; that requires a DSi or 3DS
with a real cartridge.

## Limits

- SSLv3 and RC4 exist only in `dswt-legacy-tls`. Wonder Trade keeps its pinned
  TLS 1.2 profile.
- DNS is authoritative only for the listed retail names. It never recurses or
  forwards, and rate-limits per network and globally.
- Gen IV Wi-Fi still needs an open or WEP network on a DS; a DSi or 3DS cannot
  use WEP in DS mode.
