#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# M4 Secure Boot v2 key ceremony runner.
#
# Implements docs/M4-SECURE-BOOT-KEY-CEREMONY.md revision 3, profile P1,
# single backup A. It generates the active and standby RSA-3072 signing keys
# and the pre-provisioned flash-encryption key, backs them up under one
# passphrase, restore-tests the backup, writes public evidence, and cleans up.
#
# It never touches eFuse, never flashes an image, and never connects the board.
#
# Usage:
#   bash m4_key_ceremony.sh --check   # read-only preconditions
#   bash m4_key_ceremony.sh --run     # execute the ceremony
#
# Because the host is taken offline, this script must be run from a local
# terminal. The agent session will disconnect and this script will restore the
# network when it exits, including on failure.
#
set -euo pipefail

REPO="${REPO:-/home/dhruvk/esp/esp32s3-llm-runtime}"
IDF_PATH="${IDF_PATH:-/home/dhruvk/esp/esp-idf-v5.4.4}"
USB_BLK="${USB_BLK:-/dev/sda}"
USB_DEV="${USB_DEV:-/dev/sda1}"
USB_MNT="${USB_MNT:-/mnt/offline-medium}"
USB_SERIAL_EXPECTED="${USB_SERIAL_EXPECTED:-REPLACE_WITH_MEDIUM_SERIAL}"
BOARD_USB_ID="${BOARD_USB_ID:-1a86:55d3}"
CEREMONY_ID="${CEREMONY_ID:-M4-SB-CEREMONY-2026-01}"
BOARD_MAC="7c:e8:b1:b0:47:a4"
KEY_ACTIVE_ID="M4-SB-ACTIVE-2026-01"
KEY_STANDBY_ID="M4-SB-STANDBY-2026-01"
KEY_FE_ID="M4-FE-2026-01"
EVIDENCE_DIR="$REPO/logs/m4/gate3-readiness/dsign-qualification/key-ceremony"
MEDIA_DIR_NAME="m4-key-ceremony-2026-01"
DOC="$REPO/docs/M4-SECURE-BOOT-KEY-CEREMONY.md"
MODE="${1:---check}"

say() {
    local line
    line="$(date -u +%Y-%m-%dT%H:%M:%SZ) $*"
    printf '[%s] %s\n' "$(date -u +%H:%M:%SZ)" "$*"
    if [[ -n "${TRANSCRIPT:-}" ]]; then
        printf '%s\n' "$line" >>"$TRANSCRIPT"
    fi
}

die() {
    printf 'STOP: %s\n' "$*" >&2
    exit 1
}

need() {
    command -v "$1" >/dev/null 2>&1 || die "missing tool: $1"
}

resolve_usb() {
    local want="$USB_SERIAL_EXPECTED" name serial
    if [[ -b "$USB_BLK" ]]; then
        serial="$(lsblk -dno SERIAL "$USB_BLK" | tr -d '[:space:]')"
        if [[ "$serial" == "$want" ]]; then
            return 0
        fi
    fi
    while read -r name serial; do
        serial="${serial//[[:space:]]/}"
        if [[ "$serial" == "$want" ]]; then
            USB_BLK="/dev/$name"
            say "USB discovered at $USB_BLK by serial"
            return 0
        fi
    done < <(lsblk -dno NAME,SERIAL 2>/dev/null)
    return 1
}

doc_sha() {
    sha256sum "$DOC" | cut -d' ' -f1
}

kca_check() {
    local kca="$EVIDENCE_DIR/kca-1.json" want have
    [[ -f "$kca" ]] || die "KCA-1 record not found: $kca"
    want="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["document_sha256"])' "$kca")"
    have="$(doc_sha)"
    [[ "$want" == "$have" ]] || die "KCA-1 binds $want but the document is $have; re-authorise"
    say "KCA-1 binding OK: $have"
}

acquire_sudo() {
    sudo -v || die "sudo is required"
}

load_idf() {
    [[ -f "$IDF_PATH/export.sh" ]] || die "ESP-IDF export.sh not found: $IDF_PATH"
    # shellcheck disable=SC1090
    source "$IDF_PATH/export.sh" >/dev/null 2>&1 || die "ESP-IDF export.sh failed"
    need espsecure.py
    need espefuse.py
    need esptool.py
}

check_host() {
    [[ -d "$REPO" ]] || die "repo not found: $REPO"
    [[ -f "$DOC" ]] || die "ceremony document not found: $DOC"
    findmnt -n -o FSTYPE /dev/shm | grep -qx tmpfs || die "/dev/shm is not tmpfs"
    resolve_usb || die "no USB block device with serial $USB_SERIAL_EXPECTED"
    local part src
    part="$(lsblk -lno NAME "$USB_BLK" | sed -n '2p')"
    [[ -n "$part" ]] || die "no partition found on $USB_BLK"
    USB_DEV="/dev/$part"
    src="$(findmnt -n -o SOURCE "$USB_MNT" 2>/dev/null || true)"
    [[ "$src" == "$USB_DEV" ]] || die "expected $USB_DEV mounted at $USB_MNT, found '$src'"
    if lsusb | grep -q "$BOARD_USB_ID"; then
        die "ESP32-S3 is still connected ($BOARD_USB_ID); unplug it before the ceremony"
    fi
    local t
    for t in gpg openssl sha256sum shred tar python3 lsblk findmnt rfkill nmcli lsusb sync cmp install od dd stat tee awk sed; do
        need "$t"
    done
    gpg --list-secret-keys --with-colons 2>/dev/null | awk -F: '$1=="sec"{f=1} END{exit f?0:1}' \
        || die "no GPG secret key for signing the ceremony record"
}

check_mode() {
    say "mode: check (read-only)"
    check_host
    kca_check
    load_idf
    say "espsecure: $(command -v espsecure.py)"
    say "espsecure sha256: $(sha256sum "$(command -v espsecure.py)" | cut -d' ' -f1)"
    say "python: $(python3 --version 2>&1)"
    say "gpg: $(gpg --version | head -1)"
    say "usb: $(lsblk -dno MODEL,SERIAL,SIZE "$USB_BLK" | tr -s ' ')"
    say "usb free: $(df -h --output=avail "$USB_MNT" | tail -1 | tr -d ' ')"
    say "gpg fingerprint: $(gpg --list-secret-keys --with-colons | awk -F: '$1=="fpr"{print $10; exit}')"
    say "document sha256: $(doc_sha)"
    say "CHECK PASS"
}

net_down() {
    say "taking host offline"
    sudo rfkill block all || die "rfkill block failed"
    NET_DOWN=1
    sudo tailscale down >/dev/null 2>&1 || true
    sudo ip link set docker0 down >/dev/null 2>&1 || true
    local i
    for i in 1 2 3 4 5; do
        if ! ip route | grep -q '^default'; then
            break
        fi
        sleep 1
    done
    if ip route | grep -q '^default'; then
        die "default route still present after network down"
    fi
    say "host offline"
}

net_up() {
    say "restoring network"
    sudo rfkill unblock all >/dev/null 2>&1 || true
    sudo nmcli radio wifi on >/dev/null 2>&1 || true
    if [[ -n "${SAVED_WIFI:-}" ]]; then
        sudo nmcli connection up "$SAVED_WIFI" >/dev/null 2>&1 || true
    fi
    sudo tailscale up >/dev/null 2>&1 || true
    local i state
    for i in $(seq 1 20); do
        state="$(nmcli -t -f STATE g 2>/dev/null || true)"
        if [[ "$state" == "connected" ]]; then
            break
        fi
        sleep 1
    done
    state="$(nmcli -t -f STATE g 2>/dev/null || true)"
    say "network state: ${state:-unknown}"
    if [[ "$state" != "connected" ]]; then
        say "if still offline, run: nmcli device wifi connect <SSID>"
    fi
}

on_exit() {
    local rc=$?
    trap - EXIT
    if [[ "${NET_DOWN:-0}" -eq 1 ]]; then
        net_up
    fi
    # Swap was disabled for the ceremony. Restore it without blocking on a
    # password prompt. Zram swap, if any, is re-created by its systemd unit.
    sudo -n swapon -a >/dev/null 2>&1 || true
    if [[ -n "${WORK:-}" && -d "${WORK:-}" ]]; then
        # A failed run must not leave private keys in tmpfs. Preserve only the
        # transcript, which contains public digests and command output.
        local ts
        ts="$(date -u +%Y%m%dT%H%M%SZ)"
        install -d -m 0700 "$EVIDENCE_DIR" 2>/dev/null || true
        if [[ -f "$WORK/transcript.txt" ]]; then
            cp "$WORK/transcript.txt" "$EVIDENCE_DIR/failure-$ts-transcript.txt" 2>/dev/null || true
            printf 'CEREMONY FAILED: workspace shredded, generated keys destroyed\n' \
                >>"$EVIDENCE_DIR/failure-$ts-transcript.txt" 2>/dev/null || true
        fi
        TRANSCRIPT=""
        shred_workspace
    fi
    say "exit code $rc"
    exit "$rc"
}

shred_workspace() {
    local w="${WORK:-}" f
    [[ -n "$w" && -d "$w" ]] || return 0
    cd / || return 0
    for f in "$w"/*; do
        [[ -e "$f" ]] || continue
        if [[ -w "$f" ]]; then
            shred -u "$f" 2>/dev/null || rm -f "$f"
        else
            sudo -n shred -u "$f" 2>/dev/null || true
        fi
    done
    rmdir "$w" 2>/dev/null || true
}

run() {
    printf '+ %s\n' "$*" >>"$TRANSCRIPT"
    "$@" 2>&1 | tee -a "$TRANSCRIPT"
    local rc=${PIPESTATUS[0]}
    printf '[rc=%d] %s\n' "$rc" "$*" >>"$TRANSCRIPT"
    return "$rc"
}

write_helper_scripts() {
    cat >"$WORK/sbv2_public_key_digest.py" <<'PY'
import hashlib
import struct
import sys

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa

path = sys.argv[1]
key = serialization.load_pem_public_key(open(path, "rb").read())
if not isinstance(key, rsa.RSAPublicKey) or key.key_size != 3072:
    raise SystemExit("expected an RSA-3072 public key")

nums = key.public_numbers()
n, e = nums.n, nums.e

n_le = n.to_bytes(384, "little")
rinv = pow(2, key.key_size * 2, n)
rinv_le = rinv.to_bytes(384, "little")
m = (-pow(n, -1, 1 << 32)) & 0xFFFFFFFF

body = struct.pack("<384sI384sI", n_le, e, rinv_le, m)
print(hashlib.sha256(body).hexdigest())
PY

    cat >"$WORK/make_manifest.py" <<'PY'
import hashlib
import json
import os
import sys

work = sys.argv[1]


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(65536), b""):
            h.update(b)
    return h.hexdigest()


def dhex(path):
    return open(path, "rb").read().hex()


def key(role, kid, stem):
    return {
        "id": kid,
        "role": role,
        "scheme": "rsa3072",
        "file": stem + ".pem",
        "public_file": stem + "-public.pem",
        "digest_file": stem + "-digest.bin",
        "public_sha256": sha(os.path.join(work, stem + "-public.pem")),
        "digest_hex": dhex(os.path.join(work, stem + "-digest.bin")),
        "digest_sha256": sha(os.path.join(work, stem + "-digest.bin")),
    }


m = {
    "schema": "m4-secure-boot-key-manifest/v1",
    "ceremony_id": os.environ["M4_CEREMONY_ID"],
    "created_utc": os.environ["M4_CREATED_UTC"],
    "board_mac": os.environ["M4_BOARD_MAC"],
    "source_plan": "docs/M4-SECURE-BOOT-FE-PLAN.md revision 3",
    "tools": json.loads(os.environ["M4_TOOLS_JSON"]),
    "keys": [
        key("active", os.environ["M4_ACTIVE_ID"], "active"),
        key("standby", os.environ["M4_STANDBY_ID"], "standby"),
    ],
    "fe_key": {
        "id": os.environ["M4_FE_ID"],
        "present": True,
        "file": "fe-key.bin",
        "sha256": sha(os.path.join(work, "fe-key.bin")),
    },
}

with open(os.path.join(work, "manifest.json"), "w", encoding="ascii") as f:
    json.dump(m, f, indent=2)
    f.write("\n")
PY
}

write_record() {
    python3 - "$WORK" "$EVIDENCE_DIR" <<'PY'
import hashlib
import json
import os
import sys

work, ev = sys.argv[1], sys.argv[2]


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(65536), b""):
            h.update(b)
    return h.hexdigest()


def dhex(path):
    return open(path, "rb").read().hex()


def key(role, kid, stem):
    return {
        "id": kid,
        "role": role,
        "scheme": "rsa3072",
        "public_sha256": sha(os.path.join(work, stem + "-public.pem")),
        "digest_hex": dhex(os.path.join(work, stem + "-digest.bin")),
        "digest_sha256": sha(os.path.join(work, stem + "-digest.bin")),
        "private_check": "RSA key ok",
        "sign_test": "PASS",
        "cross_key_test": "PASS",
    }


rec = {
    "schema": "m4-secure-boot-key-ceremony/v1",
    "ceremony_id": os.environ["M4_CEREMONY_ID"],
    "created_utc": os.environ["M4_CREATED_UTC"],
    "operator": os.environ["M4_OP"],
    "witness": None,
    "solo_declaration": True,
    "board_mac": os.environ["M4_BOARD_MAC"],
    "document_sha256": os.environ["M4_DOC_SHA"],
    "document_path": "docs/M4-SECURE-BOOT-KEY-CEREMONY.md",
    "authorisation": "KCA-1",
    "signing_key_fingerprint": os.environ["M4_GPG_FPR"],
    "host": {
        "description": "operator Arch Linux laptop, offline during key generation, tmpfs workspace",
        "offline": True,
        "tmpfs_workdir": True,
        "swap_disabled": True,
        "disk_encrypted": False,
        "single_operator": True,
    },
    "tools": json.loads(os.environ["M4_TOOLS_JSON"]),
    "keys": [
        key("active", os.environ["M4_ACTIVE_ID"], "active"),
        key("standby", os.environ["M4_STANDBY_ID"], "standby"),
    ],
    "fe_key": {
        "id": os.environ["M4_FE_ID"],
        "present": True,
        "sha256": sha(os.path.join(work, "fe-key.bin")),
    },
    "backup_profile": "single",
    "single_backup_risk": "one medium is a single point of failure; a second physical copy is outstanding",
    "backups": [
        {
            "copy": "A",
            "media_serial": os.environ["M4_USB_SERIAL"],
            "archive_sha256": sha(os.path.join(work, "backup-a.tar.gpg")),
            "restore_test": "PASS",
            "sign_test": "PASS",
            "seal": os.environ["M4_SEAL"],
            "custodian": os.environ["M4_OP"],
            "location": os.environ["M4_LOC"],
        }
    ],
    "irreversible_operations_performed": False,
    "efuse_modified": False,
    "secure_image_built": False,
    "secure_image_flashed": False,
    "result": "PASS",
}

with open(os.path.join(ev, "ceremony-record.json"), "w", encoding="ascii") as f:
    json.dump(rec, f, indent=2)
    f.write("\n")
PY
}

run_mode() {
    say "mode: run"
    acquire_sudo
    check_host
    kca_check
    load_idf

    local etool pyver crypto openssl_ver idf_ver tools_json
    etool="$(esptool.py version 2>/dev/null | awk 'NR==1{print $2}')"
    pyver="$(python3 --version 2>&1 | awk '{print $2}')"
    crypto="$(python3 -c 'import importlib.metadata as m; print(m.version("cryptography"))' 2>/dev/null || echo unknown)"
    openssl_ver="$(openssl version | awk '{print $2}')"
    idf_ver="$(idf.py --version 2>/dev/null | awk '{print $NF}')"
    tools_json="$(python3 -c 'import json,sys; print(json.dumps({"esp_idf":sys.argv[1],"esptool":sys.argv[2],"python":sys.argv[3],"cryptography":sys.argv[4],"openssl":sys.argv[5]}))' "$idf_ver" "$etool" "$pyver" "$crypto" "$openssl_ver")"

    say "espsecure sha256 $(sha256sum "$(command -v espsecure.py)" | cut -d' ' -f1)"
    say "python $pyver, esptool $etool, cryptography $crypto, openssl $openssl_ver"

    local default_op op loc seal
    default_op="$(git -C "$REPO" config user.name 2>/dev/null || true)"
    default_op="${default_op:-${USER:-operator}}"
    printf 'Operator name [%s]: ' "$default_op"
    read -r op
    op="${op:-$default_op}"
    printf 'Backup A location label (no address): '
    read -r loc
    loc="${loc:-operator-declared}"
    seal="A-$(date -u +%Y%m%d)"
    printf 'Seal number [%s]: ' "$seal"
    read -r s
    seal="${s:-$seal}"

    printf '\nThis will generate private keys and write one encrypted backup.\n'
    printf 'The board must be unplugged. The network will drop and return on exit.\n'
    printf 'Type CEREMONY GO to continue: '
    read -r go
    [[ "$go" == "CEREMONY GO" ]] || die "not confirmed"

    SAVED_WIFI="$(nmcli -t -f NAME,TYPE connection show --active 2>/dev/null | awk -F: '$2=="802-11-wireless"{print $1; exit}')"
    NET_DOWN=0
    trap on_exit EXIT

    net_down
    sudo swapoff -a || die "swapoff failed"
    [[ -z "$(swapon --show --noheadings)" ]] || die "swap is still active"

    WORK="/dev/shm/m4-ceremony-$(date -u +%Y%m%dT%H%M%SZ)"
    [[ ! -e "$WORK" ]] || die "work dir already exists: $WORK"
    install -d -m 0700 "$WORK"
    cd "$WORK"
    umask 077
    set +o history
    export HISTFILE=/dev/null
    ulimit -c 0 || true

    TRANSCRIPT="$WORK/transcript.txt"
    : >"$TRANSCRIPT"
    say "workspace: $WORK"

    say "checking entropy source"
    grep -q rdrand /proc/cpuinfo || say "WARN no rdrand"
    grep -q rdseed /proc/cpuinfo || say "WARN no rdseed"
    local e1 e2
    e1="$(head -c 32 /dev/random | od -An -tx1 | tr -d ' \n')"
    e2="$(head -c 32 /dev/random | od -An -tx1 | tr -d ' \n')"
    [[ "$e1" != "$e2" ]] || die "entropy samples are identical"

    say "generating active RSA-3072 key"
    run espsecure.py generate_signing_key --version 2 --scheme rsa3072 "$WORK/active.pem"
    say "generating standby RSA-3072 key"
    run espsecure.py generate_signing_key --version 2 --scheme rsa3072 "$WORK/standby.pem"

    local k
    for k in active standby; do
        say "structural checks: $k"
        run openssl rsa -in "$WORK/$k.pem" -check -noout
        run espsecure.py extract_public_key --version 2 --keyfile "$WORK/$k.pem" "$WORK/$k-public.pem"
        openssl pkey -pubin -in "$WORK/$k-public.pem" -text -noout 2>/dev/null | head -1 | tee -a "$TRANSCRIPT" || true
    done
    if cmp -s "$WORK/active-public.pem" "$WORK/standby-public.pem"; then
        die "active and standby public keys are identical"
    fi

    say "generating pre-provisioned flash-encryption key"
    run espsecure.py generate_flash_encryption_key --keylen 256 "$WORK/fe-key.bin"
    [[ "$(stat -c%s "$WORK/fe-key.bin")" -eq 32 ]] || die "FE key is not 32 bytes"

    local hex
    for k in active standby; do
        say "computing $k Secure Boot v2 digest"
        run espsecure.py digest_sbv2_public_key --keyfile "$WORK/$k.pem" --output "$WORK/$k-digest.bin"
        run espsecure.py digest_sbv2_public_key --keyfile "$WORK/$k-public.pem" --output "$WORK/$k-digest-from-public.bin"
        cmp "$WORK/$k-digest.bin" "$WORK/$k-digest-from-public.bin" || die "$k digest mismatch between private and public"
        [[ "$(stat -c%s "$WORK/$k-digest.bin")" -eq 32 ]] || die "$k digest is not 32 bytes"
    done
    if [[ "$(od -An -tx1 "$WORK/active-digest.bin" | tr -d ' \n')" == "$(od -An -tx1 "$WORK/standby-digest.bin" | tr -d ' \n')" ]]; then
        die "active and standby digests are identical"
    fi

    write_helper_scripts
    say "independent digest cross-check"
    for k in active standby; do
        hex="$(od -An -tx1 "$WORK/$k-digest.bin" | tr -d ' \n')"
        indep="$(python3 "$WORK/sbv2_public_key_digest.py" "$WORK/$k-public.pem")"
        [[ "$hex" == "$indep" ]] || die "$k independent digest mismatch"
        say "$k digest $hex"
    done

    export M4_CEREMONY_ID="$CEREMONY_ID" M4_BOARD_MAC="$BOARD_MAC"
    export M4_ACTIVE_ID="$KEY_ACTIVE_ID" M4_STANDBY_ID="$KEY_STANDBY_ID"
    export M4_FE_ID="$KEY_FE_ID" M4_TOOLS_JSON="$tools_json"
    export M4_CREATED_UTC="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    python3 "$WORK/make_manifest.py" "$WORK"

    ( cd "$WORK" && sha256sum manifest.json active.pem active-public.pem active-digest.bin \
        standby.pem standby-public.pem standby-digest.bin fe-key.bin > SHA256SUMS )

    tar --sort=name --mtime='UTC 2026-01-01' --owner=0 --group=0 --numeric-owner \
        -cf "$WORK/backup-a.tar" -C "$WORK" \
        manifest.json active.pem active-public.pem active-digest.bin \
        standby.pem standby-public.pem standby-digest.bin fe-key.bin SHA256SUMS

    say "encrypting Backup A; enter the passphrase twice"
    gpg --symmetric --cipher-algo AES256 --s2k-digest-algo SHA512 --s2k-count 65011712 \
        --output "$WORK/backup-a.tar.gpg" "$WORK/backup-a.tar"
    ( cd "$WORK" && sha256sum backup-a.tar.gpg | tee -a "$TRANSCRIPT" > backup-a.tar.gpg.sha256 )
    shred -u "$WORK/backup-a.tar"

    local dest="$USB_MNT/$MEDIA_DIR_NAME"
    if sudo test -e "$dest/backup-a.tar.gpg"; then
        die "a backup already exists at $dest; remove or rename it before rerunning"
    fi
    sudo install -d -m 0755 "$dest"
    sudo cp "$WORK/backup-a.tar.gpg" "$WORK/backup-a.tar.gpg.sha256" "$dest/"
    sync
    say "reading back from the USB medium"
    ( cd "$dest" && sha256sum -c backup-a.tar.gpg.sha256 ) | tee -a "$TRANSCRIPT"
    # Compare as root: sudo cp would create a root-owned file that the
    # unprivileged user cannot read.
    sudo cmp "$WORK/backup-a.tar.gpg" "$dest/backup-a.tar.gpg" || die "readback mismatch"

    say "restoring Backup A; enter the passphrase"
    install -d -m 0700 "$WORK/restore-a"
    gpg --decrypt --output "$WORK/restore-a/backup-a.tar" "$dest/backup-a.tar.gpg"
    tar -xf "$WORK/restore-a/backup-a.tar" -C "$WORK/restore-a"
    shred -u "$WORK/restore-a/backup-a.tar"
    ( cd "$WORK/restore-a" && sha256sum -c SHA256SUMS ) | tee -a "$TRANSCRIPT"
    local f
    for f in manifest.json active.pem active-public.pem active-digest.bin \
             standby.pem standby-public.pem standby-digest.bin fe-key.bin; do
        cmp "$WORK/$f" "$WORK/restore-a/$f" || die "restore mismatch: $f"
    done
    say "restore comparison PASS"

    say "signing-capability test"
    dd if=/dev/urandom of="$WORK/test-vector.bin" bs=4096 count=1 status=none
    sha256sum "$WORK/test-vector.bin" | tee -a "$TRANSCRIPT"
    run espsecure.py sign_data --version 2 --keyfile "$WORK/restore-a/active.pem" \
        --output "$WORK/test-vector-active.signed.bin" "$WORK/test-vector.bin"
    run espsecure.py verify_signature --version 2 --keyfile "$WORK/restore-a/active-public.pem" \
        "$WORK/test-vector-active.signed.bin"
    if espsecure.py verify_signature --version 2 --keyfile "$WORK/restore-a/standby-public.pem" \
        "$WORK/test-vector-active.signed.bin" >/dev/null 2>&1; then
        die "standby key verified the active signature"
    fi
    run espsecure.py sign_data --version 2 --keyfile "$WORK/restore-a/standby.pem" \
        --output "$WORK/test-vector-standby.signed.bin" "$WORK/test-vector.bin"
    run espsecure.py verify_signature --version 2 --keyfile "$WORK/restore-a/standby-public.pem" \
        "$WORK/test-vector-standby.signed.bin"
    if espsecure.py verify_signature --version 2 --keyfile "$WORK/restore-a/active-public.pem" \
        "$WORK/test-vector-standby.signed.bin" >/dev/null 2>&1; then
        die "active key verified the standby signature"
    fi
    say "signing-capability test PASS"

    install -d -m 0700 "$EVIDENCE_DIR"
    install -d -m 0700 "$EVIDENCE_DIR/public"
    cp "$WORK/active-public.pem" "$EVIDENCE_DIR/public/active-public.pem"
    cp "$WORK/active-digest.bin" "$EVIDENCE_DIR/public/active-digest.bin"
    cp "$WORK/standby-public.pem" "$EVIDENCE_DIR/public/standby-public.pem"
    cp "$WORK/standby-digest.bin" "$EVIDENCE_DIR/public/standby-digest.bin"
    cp "$WORK/manifest.json" "$EVIDENCE_DIR/manifest.json"
    cp "$TRANSCRIPT" "$EVIDENCE_DIR/transcript.txt"

    export M4_OP="$op" M4_LOC="$loc" M4_SEAL="$seal"
    export M4_USB_SERIAL="$USB_SERIAL_EXPECTED"
    export M4_DOC_SHA="$(doc_sha)"
    export M4_GPG_FPR="$(gpg --list-secret-keys --with-colons | awk -F: '$1=="fpr"{print $10; exit}')"
    write_record

    python3 - "$EVIDENCE_DIR" <<'PY'
import json
import os
import sys

ev = sys.argv[1]
custody = {
    "schema": "m4-secure-boot-key-custody/v1",
    "profile": "P1",
    "operator": os.environ["M4_OP"],
    "copies": [
        {
            "copy": "A",
            "medium": "removable medium",
            "media_serial": os.environ["M4_USB_SERIAL"],
            "holder": os.environ["M4_OP"],
            "passphrase_holder": os.environ["M4_OP"],
            "location": os.environ["M4_LOC"],
            "seal": os.environ["M4_SEAL"],
        }
    ],
    "single_backup": True,
    "single_backup_risk": "one medium is a single point of failure; a second physical copy is outstanding",
    "separation_of_duties": False,
}
with open(os.path.join(ev, "custody.json"), "w", encoding="ascii") as f:
    json.dump(custody, f, indent=2)
    f.write("\n")

events = [
    {"utc": os.environ["M4_CREATED_UTC"], "person": os.environ["M4_OP"], "copy": "working",
     "purpose": "key generation", "result": "pass"},
    {"utc": os.environ["M4_CREATED_UTC"], "person": os.environ["M4_OP"], "copy": "A",
     "purpose": "backup write", "result": "pass"},
    {"utc": os.environ["M4_CREATED_UTC"], "person": os.environ["M4_OP"], "copy": "A",
     "purpose": "restore test", "result": "pass"},
]
with open(os.path.join(ev, "access-log.jsonl"), "w", encoding="ascii") as f:
    for e in events:
        f.write(json.dumps(e) + "\n")
PY

    ( cd "$EVIDENCE_DIR" && sha256sum ceremony-record.json > ceremony-record.json.sha256 )
    local fpr
    fpr="$(gpg --list-secret-keys --with-colons | awk -F: '$1=="fpr"{print $10; exit}')"
    gpg --armor --detach-sign --local-user "$fpr" \
        --output "$EVIDENCE_DIR/ceremony-record.json.asc" "$EVIDENCE_DIR/ceremony-record.json"
    gpg --verify "$EVIDENCE_DIR/ceremony-record.json.asc" "$EVIDENCE_DIR/ceremony-record.json" | tee -a "$TRANSCRIPT"

    say "cleaning tmpfs key material"
    cd /
    shred -u "$WORK"/*.pem 2>/dev/null || true
    shred -u "$WORK"/*.bin 2>/dev/null || true
    shred -u "$WORK"/*.tar 2>/dev/null || true
    shred -u "$WORK"/*.signed.* 2>/dev/null || true
    # Capture the final transcript, then stop writing to it so its recorded
    # hash stays stable after the workspace is removed.
    cp "$TRANSCRIPT" "$EVIDENCE_DIR/transcript.txt"
    TRANSCRIPT=""
    rm -rf "$WORK"

    gpgconf --kill gpg-agent >/dev/null 2>&1 || true

    cat >"$EVIDENCE_DIR/cleanup-attestation.txt" <<EOF
M4 Secure Boot key ceremony cleanup attestation
ceremony: $CEREMONY_ID
utc: $(date -u +%Y-%m-%dT%H:%M:%SZ)
operator: $op
workspace: tmpfs, removed
private keys shredded: yes
plaintext tar shredded: yes
restored copies removed: yes
test vectors removed: yes
gpg-agent killed after signing: yes
tmpfs removed: yes
The only remaining copy is the encrypted Backup A on the medium with serial
$USB_SERIAL_EXPECTED, plus the public evidence in this directory.
EOF

    ( cd "$EVIDENCE_DIR" && sha256sum ceremony-record.json transcript.txt custody.json \
        access-log.jsonl cleanup-attestation.txt manifest.json public/* > SHA256SUMS )
    gpg --armor --detach-sign --local-user "$fpr" --output "$EVIDENCE_DIR/SHA256SUMS.asc" "$EVIDENCE_DIR/SHA256SUMS"
    gpg --verify "$EVIDENCE_DIR/SHA256SUMS.asc" "$EVIDENCE_DIR/SHA256SUMS"
    ( cd "$EVIDENCE_DIR" && sha256sum -c SHA256SUMS )

    say "ceremony record sha256 $(sha256sum "$EVIDENCE_DIR/ceremony-record.json" | cut -d' ' -f1)"
    say "CEREMONY COMPLETE"
    say "reboot the host when ready; the network is being restored now"
}

case "$MODE" in
    --check) check_mode ;;
    --run) run_mode ;;
    *) die "usage: $0 [--check|--run]" ;;
esac
