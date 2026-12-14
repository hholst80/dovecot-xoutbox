# dovecot-xoutbox

A C99 plugin for Dovecot 2.4 that submits mail through an IMAP mailbox.
It advertises `XOUTBOX=OUTBOX` and waits for a local submission program
before committing the mailbox transaction.

```text
C: A1 UID COPY 42 OUTBOX
S: A1 OK [COPYUID 123 42 17] Copy completed.
```

The client can also use `APPEND` for a new message or `COPY` for a saved
message. By default a successful submission leaves a copy in OUTBOX. The plugin
rejects multi-message transactions and moves into OUTBOX. Flag changes
and reads never invoke the program.

## Build

Install a C compiler, Make and development headers that match the running
Dovecot ABI. On Debian 13 these packages are `gcc libc6-dev make dovecot-dev`.
The Makefile uses `-std=c99` and maps the Dovecot headers' `typeof` to
the compiler's `__typeof__` extension.

```sh
make
sudo make install
```

Override `DOVECOT_INCLUDE`, `MODULEDIR` or `SUBMIT` on the make command
line as needed. Use the same settings for installation, which rebuilds
the plugin. Use `DESTDIR` for staged installation.

## Submission program

Install an administrator-controlled executable at
`/usr/local/libexec/xoutbox-submit` before enabling the plugin.
The plugin runs it with the mail user's privileges. The first argument
is the Dovecot username. Standard input contains the full stored message,
including any Bcc header. The plugin sets a 30-second input idle timeout.
It passes the staged byte count in `XOUTBOX_SIZE`. Compare it with the
bytes read before invoking the MTA. Early EOF may indicate a lost writer.

The optional [xoutbox-submit](https://github.com/hholst80/xoutbox-submit)
helper checks this length and can file a private Maildir copy. It accepts
the default executable path or
the explicit `SUBMIT=/usr/local/libexec/dovecot-submit` entry point.
Keep existing custom adapters at a separate path if installing that helper.

The program must authorize the account and sender, select an authorized
envelope sender, validate recipients and prevent disclosure of blind
recipients. Return zero only after the local MTA accepts the message.
Any other exit code or execution failure results in an IMAP error.
Keep the executable and its parent directories outside user control.

For one trusted test account, a minimal Postfix adapter can stage input
and check the length before submission. This example fixes the envelope
sender and assumes separate header and recipient policy at the MTA.

```sh
#!/bin/sh
set -eu
[ "$1" = "alice@example.org" ] || exit 77
umask 077
file=$(mktemp)
trap 'rm -f "$file"' EXIT
cat > "$file"
[ "$(wc -c < "$file")" -eq "$XOUTBOX_SIZE" ] || exit 65
/usr/sbin/sendmail -i -t -f alice@example.org < "$file"
```

## Dovecot configuration

Merge these settings into the existing private inbox namespace and IMAP
service. Enable the plugin only for accounts authorized to submit mail.
Use the exact mailbox name `OUTBOX`. Remove any IMAPSieve rule that
would also submit these messages. Restart Dovecot after installation.

```text
namespace inbox {
  mailbox OUTBOX {
    auto = create
  }
}
protocol imap {
  mail_plugins {
    xoutbox = yes
  }
}
```

**Copying mail into OUTBOX sends it.** Exclude OUTBOX from IMAP restores
and automatic synchronization. Restrict access to its owner.

## Optional server filing

Install a helper that honors the per-call variable `XOUTBOXSENT`. Older
versions of xoutbox-submit always filed a copy. Upgrade both components
together before enabling this option. Configure the helper's destination,
recovery, owner notifications and outbox cleanup first. Then add this
setting inside `protocol imap` for the applicable accounts.

```text
imap_capability {
  "XOUTBOXSENT=Sent" = yes
}
```

The value names the separate Sent mailbox configured in the helper.
The plugin sets `XOUTBOXSENT=0` on each submission by default. To request
server filing, issue this command after login and before selecting a mailbox.

```text
C: A1 ENABLE XOUTBOXSENT
S: * ENABLED XOUTBOXSENT
S: A1 OK Enabled.
```

Check both responses. After activation the plugin passes `XOUTBOXSENT=1`
for all outbox submissions on this connection. The client must then skip
its own automatic Sent copy. Other connections keep their own state.

On an enabled connection the plugin commits OUTBOX, then immediately
expunges only the assigned UID after checking UIDVALIDITY. The helper
must have saved Sent or recorded a durable filing request. An APPENDUID
or COPYUID can therefore refer to a copy already removed. Cleanup failure
does not invalidate acceptance. Keep autoexpunge as a fallback.
The integration tests in xoutbox-submit cover both modes.

## Results and recovery

- A successful single-message append or copy confirms helper acceptance
  and storage. Check the source UID in `COPYUID` when using `UID COPY`.
  [A nonexistent UID can produce OK without a copy](https://www.rfc-editor.org/rfc/rfc9051.html#section-6.4.9).
- A helper failure rolls back the mailbox transaction. A timeout or
  disconnected session can leave the submission result unknown.
- The MTA and mailbox have separate transactions. A storage failure after
  acceptance can leave a queued message without an OUTBOX copy. Check
  the MTA logs before retrying. Never retry automatically.
- Acceptance confirms local handoff. Final delivery can still fail.

## Integration tests

Run in a disposable container. The test installs a temporary helper,
starts a loopback-only Dovecot server with Maildir, and leaves Postfix
offline so the test can inspect its maildrop queue.

```sh
docker build -f tests/Dockerfile -t dovecot-xoutbox-test .
docker run --rm --network none dovecot-xoutbox-test
```

The container runs `make test`. The suite checks all three commands,
exit codes 0, 1 and 75, missing executables, multiple messages, large
messages, missing UIDs, moves, flags and rollback. The missing executable
test intentionally logs an exec failure. The offline Postfix pickup
warning is expected.

## License

[MIT](LICENSE).
