# Patched ROMs have the server's IPv4 address built in. Keep that address for existing players.
resource "hcloud_primary_ip" "ipv4" {
  name              = "dswt-ipv4"
  type              = "ipv4"
  location          = var.location
  auto_delete       = false
  delete_protection = true

  lifecycle {
    prevent_destroy = true
    ignore_changes  = [name, assignee_id, assignee_type, location]
  }
}

# Retail cartridges resolve only this address. It separates their legacy NAS
# listener from the Wonder Trade TLS listener on the pinned primary IPv4.
resource "hcloud_floating_ip" "retail" {
  name              = "dswt-retail-ipv4"
  type              = "ipv4"
  server_id         = hcloud_server.dswt.id
  delete_protection = true

  lifecycle {
    prevent_destroy = true
    ignore_changes  = [name]
  }
}

output "retail_ipv4" {
  description = "Configure this /32 on the server and use it for retail DNS answers"
  value       = hcloud_floating_ip.retail.ip_address
}

resource "hcloud_primary_ip" "ipv6" {
  name              = "dswt-ipv6"
  type              = "ipv6"
  location          = var.location
  auto_delete       = false
  delete_protection = true

  lifecycle {
    prevent_destroy = true
    ignore_changes  = [name, assignee_id, assignee_type, location]
  }
}

resource "hcloud_firewall" "dswt" {
  name = "DSWT Firewall"

  rule {
    description = "Nintendo WFC HTTP"
    direction   = "in"
    protocol    = "tcp"
    port        = "80"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "General Game"
    direction   = "in"
    protocol    = "tcp"
    port        = "443"
    source_ips  = ["0.0.0.0/0", "::/0"]
  }

  rule {
    description = "Retail cartridge DNS over TCP"
    direction   = "in"
    protocol    = "tcp"
    port        = "53"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "Retail cartridge DNS over UDP"
    direction   = "in"
    protocol    = "udp"
    port        = "53"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "GameSpy presence"
    direction   = "in"
    protocol    = "tcp"
    port        = "29900"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "GameSpy profile search"
    direction   = "in"
    protocol    = "tcp"
    port        = "29901"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "GameSpy availability and QR2"
    direction   = "in"
    protocol    = "udp"
    port        = "27900"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "GameSpy server browser"
    direction   = "in"
    protocol    = "tcp"
    port        = "28910"
    source_ips  = ["0.0.0.0/0"]
  }

  rule {
    description = "GameSpy NAT negotiation"
    direction   = "in"
    protocol    = "udp"
    port        = "27901"
    source_ips  = ["0.0.0.0/0"]
  }

  lifecycle {
    prevent_destroy = true
  }
}

resource "hcloud_server" "dswt" {
  name               = "DSWT"
  server_type        = var.server_type
  location           = var.location
  image              = var.image
  backups            = true
  firewall_ids       = [hcloud_firewall.dswt.id]
  delete_protection  = true
  rebuild_protection = true

  public_net {
    ipv4 = hcloud_primary_ip.ipv4.id
    ipv6 = hcloud_primary_ip.ipv6.id
  }

  lifecycle {
    prevent_destroy = true
    # Creation-time settings: changing any of these would rebuild the server.
    ignore_changes = [image, ssh_keys, user_data, public_net]
  }
}
