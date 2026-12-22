#!/usr/bin/env python3
"""Writes std/net/tls/rfc8448.test.baf from RFC 8448, section 3.

Section 3 of RFC 8448 ("Example Handshake Traces for TLS 1.3") traces a
complete 1-RTT handshake with X25519 and TLS_AES_128_GCM_SHA256: every
message, secret, key and protected record. This keeps the values the tests
check, as hex string constants named after the step that produces them.

    curl -sSfO https://www.rfc-editor.org/rfc/rfc8448.txt
    python3 tools/gen_rfc8448.py rfc8448.txt > std/net/tls/rfc8448.test.baf
    build/compiler/baf fmt std/net/tls/rfc8448.test.baf
"""
import re, sys

text = open(sys.argv[1]).read()
start = text.index("\n3.  Simple 1-RTT Handshake")
end = text.index("\n4.  Resumed 0-RTT Handshake")
lines = [
    l for l in text[start:end].replace("\f", "").split("\n")
    if not l.startswith("Thomson ") and not l.startswith("RFC 8448 ")
]

entries = []  # (role, step, field, hex)
role = step = None
i = 0
while i < len(lines):
    line = lines[i]
    m = re.match(r"^   \{(client|server)\}  (.*)$", line)
    if m:
        role, step = m.group(1), m.group(2)
        i += 1
        continue
    m = re.match(r"^      (.+?) \((\d+) octets\):\s*(.*)$", line)
    if m:
        field, count, rest = m.group(1), int(m.group(2)), m.group(3)
        octets = [] if rest == "(empty)" else rest.split()
        i += 1
        while len(octets) < count:
            if lines[i].strip():
                octets += lines[i].split()
            i += 1
        assert len(octets) == count, (step, field)
        assert all(re.fullmatch(r"[0-9a-f]{2}", o) for o in octets), (step, field)
        entries.append((role, step, field, "".join(octets)))
        continue
    i += 1

# Names for the entries the tests use, keyed by role, the start of the step
# and the field. Steps that occur twice for one role are told apart by order.
names = [
    ("client", "create an ephemeral x25519", "private key", "client_private_key"),
    ("client", "create an ephemeral x25519", "public key", "client_public_key"),
    ("client", "construct a ClientHello", "ClientHello", "client_hello"),
    ("client", "send handshake record", "complete record", "client_hello_record"),
    ("server", 'extract secret "early"', "secret", "early_secret"),
    ("server", "create an ephemeral x25519", "private key", "server_private_key"),
    ("server", "create an ephemeral x25519", "public key", "server_public_key"),
    ("server", "construct a ServerHello", "ServerHello", "server_hello"),
    ("server", 'derive secret for handshake "tls13 derived"', "expanded", "derived_for_handshake"),
    ("server", 'extract secret "handshake"', "IKM", "shared_secret"),
    ("server", 'extract secret "handshake"', "secret", "handshake_secret"),
    ("server", 'derive secret "tls13 c hs traffic"', "hash", "hash_server_hello"),
    ("server", 'derive secret "tls13 c hs traffic"', "info", "c_hs_traffic_info"),
    ("server", 'derive secret "tls13 c hs traffic"', "expanded", "c_hs_traffic"),
    ("server", 'derive secret "tls13 s hs traffic"', "expanded", "s_hs_traffic"),
    ("server", 'derive secret for master "tls13 derived"', "expanded", "derived_for_master"),
    ("server", 'extract secret "master"', "secret", "master_secret"),
    ("server", "send handshake record", "complete record", "server_hello_record"),
    ("server", "derive write traffic keys for handshake data", "key info", "key_info"),
    ("server", "derive write traffic keys for handshake data", "key expanded", "s_hs_key"),
    ("server", "derive write traffic keys for handshake data", "iv info", "iv_info"),
    ("server", "derive write traffic keys for handshake data", "iv expanded", "s_hs_iv"),
    ("server", "construct an EncryptedExtensions", "EncryptedExtensions", "encrypted_extensions"),
    ("server", "construct a Certificate handshake", "Certificate", "certificate"),
    ("server", "construct a CertificateVerify", "CertificateVerify", "certificate_verify"),
    ("server", 'calculate finished "tls13 finished"', "expanded", "s_finished_key"),
    ("server", 'calculate finished "tls13 finished"', "finished", "s_finished"),
    ("server", "construct a Finished", "Finished", "server_finished"),
    ("server", "send handshake record#2", "payload", "server_flight"),
    ("server", "send handshake record#2", "complete record", "server_flight_record"),
    ("server", 'derive secret "tls13 c ap traffic"', "hash", "hash_server_finished"),
    ("server", 'derive secret "tls13 c ap traffic"', "expanded", "c_ap_traffic"),
    ("server", 'derive secret "tls13 s ap traffic"', "expanded", "s_ap_traffic"),
    ("server", 'derive secret "tls13 exp master"', "expanded", "exp_master"),
    ("server", "derive write traffic keys for application data", "key expanded", "s_ap_key"),
    ("server", "derive write traffic keys for application data", "iv expanded", "s_ap_iv"),
    ("server", "derive read traffic keys for handshake data", "key expanded", "c_hs_key"),
    ("server", "derive read traffic keys for handshake data", "iv expanded", "c_hs_iv"),
    ("client", 'calculate finished "tls13 finished"', "expanded", "c_finished_key"),
    ("client", 'calculate finished "tls13 finished"', "finished", "c_finished"),
    ("client", "construct a Finished", "Finished", "client_finished"),
    ("client", "send handshake record#2", "complete record", "client_finished_record"),
    ("client", "derive write traffic keys for application data", "key expanded", "c_ap_key"),
    ("client", "derive write traffic keys for application data", "iv expanded", "c_ap_iv"),
    ("client", 'derive secret "tls13 res master"', "hash", "hash_client_finished"),
    ("client", 'derive secret "tls13 res master"', "expanded", "res_master"),
    ("server", 'generate resumption secret "tls13 resumption"', "hash", "ticket_nonce"),
    ("server", 'generate resumption secret "tls13 resumption"', "expanded", "resumption_psk"),
    ("server", "construct a NewSessionTicket", "NewSessionTicket", "new_session_ticket"),
    ("server", "send handshake record#3", "complete record", "new_session_ticket_record"),
    ("client", "send application_data record", "payload", "client_data"),
    ("client", "send application_data record", "complete record", "client_data_record"),
    ("server", "send application_data record", "payload", "server_data"),
    ("server", "send application_data record", "complete record", "server_data_record"),
    ("client", "send alert record", "payload", "client_alert"),
    ("client", "send alert record", "complete record", "client_alert_record"),
    ("server", "send alert record", "complete record", "server_alert_record"),
]

seen = {}
keyed = {}
for role, step, field, value in entries:
    seen_key = (role, step, field)
    seen[seen_key] = seen.get(seen_key, 0) + 1
    n = seen[seen_key]
    keyed[(role, step + ("" if n == 1 else f"#{n}"), field)] = value

out = [
    "// Generated by tools/gen_rfc8448.py from RFC 8448, section 3: a 1-RTT",
    "// handshake with X25519 and TLS_AES_128_GCM_SHA256. Values are hex.",
    "",
]
for role, prefix, field, name in names:
    found = None
    for (r, s, f), v in keyed.items():
        if r != role or f != field:
            continue
        base, _, n = prefix.partition("#")
        sbase, _, sn = s.partition("#")
        if sbase.startswith(base) and sn == n:
            assert found is None, (role, prefix, field)
            found = v
    assert found is not None, (role, prefix, field)
    out.append(f'const rfc8448_{name} str = "{found}"')
print("\n".join(out))
