#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Keys and certificates for the test lab, made with the openssl command of this
# computer:
#
#   certs.sh <dir>
#
# <dir>/ca.crt          the CA that all lab nodes trust
# <dir>/<name>.key|crt  node1 to node4; racer and names (name0 to name199) for
#                       the fake nodes of qnot-check
# <dir>/cnonly.*        node2, with the name in the common name only
# <dir>/other-ca.crt    another CA, and <dir>/foreign.* for node2 from it
# <dir>/old.*, early.*  for the nodes old (expired) and early (not yet valid)
# <dir>/revoked.*       for the node revoked, in the list <dir>/ca.crl
#
# Only for tests: the key of the CA stays in <dir>, and a real system keeps it
# away from the nodes. Each certificate carries its node name as a Subject
# Alternative Name of type DNS, and may be used as client and as server.
set -eu

dir=$1
mkdir -p "$dir"
cd "$dir"
# A configuration of its own: that of the openssl of the QNX SDP is missing.
# The part [lab] is for "openssl ca", which can set the dates and revoke.
cat > openssl.cnf <<EOF
[req]
distinguished_name = dn
[dn]
[ca]
default_ca = lab
[lab]
database = index.txt
new_certs_dir = .
certificate = ca.crt
private_key = ca.key
rand_serial = yes
default_md = sha256
default_crl_days = 3650
policy = any
unique_subject = no
[any]
commonName = supplied
EOF
: > index.txt
export OPENSSL_CONF="$PWD/openssl.cnf"

key() {
    openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1.key" 2>/dev/null
    chmod 600 "$1.key"
}

ca() {   # ca <file> <name>
    key "$1"
    openssl req -x509 -new -key "$1.key" -subj "/CN=$2" -days 3650 -out "$1.crt" \
        -addext basicConstraints=critical,CA:true -addext keyUsage=critical,keyCertSign,cRLSign
}

request() {   # request <file> <subject> <subjectAltName or "">
    key "$1"
    openssl req -new -key "$1.key" -subj "$2" -out "$1.csr"
    {
        echo "basicConstraints=critical,CA:false"
        echo "keyUsage=critical,digitalSignature"
        echo "extendedKeyUsage=serverAuth,clientAuth"
        if [ -n "$3" ]; then echo "subjectAltName=$3"; fi
    } > "$1.ext"
}

node() {   # node <file> <ca> <subject> <subjectAltName or "">
    request "$1" "$3" "$4"
    openssl x509 -req -in "$1.csr" -CA "$2.crt" -CAkey "$2.key" -CAcreateserial \
        -days 3650 -extfile "$1.ext" -out "$1.crt" 2>/dev/null
    rm "$1.csr" "$1.ext"
}

dated() {   # dated <name> <start> <end>, of the lab CA, dates as YYMMDDhhmmssZ
    request "$1" "/CN=$1" "DNS:$1"
    openssl ca -batch -notext -in "$1.csr" -startdate "$2" -enddate "$3" \
        -extfile "$1.ext" -out "$1.crt" 2>/dev/null
    rm "$1.csr" "$1.ext" ./*.pem
}

ca ca "qnot lab CA"
ca other-ca "another CA"
for n in node1 node2 node3 node4 racer; do
    node $n ca "/CN=$n" "DNS:$n"
done
names=$(i=0; while [ $i -lt 200 ]; do printf 'DNS:name%d,' $i; i=$((i + 1)); done)
node names ca "/CN=names" "${names%,}"
node cnonly ca "/CN=node2" ""
node foreign other-ca "/CN=node2" "DNS:node2"
dated old 200101000000Z 210101000000Z
dated early 450101000000Z 460101000000Z
dated revoked "$(date -u +%y%m%d%H%M%SZ)" 360101000000Z
openssl ca -revoke revoked.crt 2>/dev/null
openssl ca -gencrl -out ca.crl 2>/dev/null
