#!/bin/sh
set -eu
# Run only inside a dedicated test container.
test -f /.dockerenv || { echo "Use a disposable Docker container (see README)" >&2; exit 1; }
work=$(mktemp -d)
chmod 755 "$work"
mkdir "$work/home"
chown 1000:1000 "$work/home"
install -m 755 tests/submit "$work/submit"
make SUBMIT="$work/submit" install
sed "s|@HOME@|$work/home|g" tests/dovecot.conf > "$work/dovecot.conf"
dovecot --version
if [ "${TEST_POSTFIX:-0}" = 1 ]; then postfix check; fi
dovecot -c "$work/dovecot.conf"
trap 'dovecot -c "$work/dovecot.conf" stop' EXIT
python3 tests/test.py "$work/home"
