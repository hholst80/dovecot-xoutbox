import imaplib
import os
import subprocess
import sys
from pathlib import Path

home = Path(sys.argv[1])
message = b"From: a@example.invalid\r\nTo: b@example.invalid\r\nSubject: Test\r\n\r\nbody\r\n"

def calls():
    path = home / "calls"
    return len(path.read_text().splitlines()) if path.exists() else 0

def check(response, expected="OK"):
    assert response[0] == expected, response
    return response[1]

with imaplib.IMAP4("127.0.0.1", timeout=10) as m:
    m.login("lab", "local-only")
    assert b"XOUTBOX=OUTBOX" in check(m.capability())[0].split()
    check(m._simple_command("ENABLE", "XOUTBOXSENT"))
    assert m.response("ENABLED")[1] == [None]
    check(m.create("Drafts"))
    check(m.append("Drafts", None, None, message))
    check(m.append("Drafts", None, None, message))
    assert calls() == 0
    count = 0
    for status in (0, 1, 75):
        (home / "status").write_text(str(status))
        for name, operation in [
            ("APPEND", lambda: m.append("OUTBOX", None, None, message)),
            ("COPY", lambda: m.copy("1", "OUTBOX")),
            ("UID COPY", lambda: m.uid("COPY", "1", "OUTBOX")),
        ]:
            check(m.select("Drafts"))
            before = calls()
            response = operation()
            print(name, status, response, flush=True)
            check(response, "NO" if status else "OK")
            if name == "UID COPY" and status == 0:
                # imaplib stores UID COPY response codes separately.
                copyuid = m.response("COPYUID")[1][-1]
                assert copyuid.split()[1:] == [b"1", b"3"], copyuid
            assert calls() == before + 1
            assert (home / "message").read_bytes().replace(b"\r\n", b"\n") == message.replace(b"\r\n", b"\n")
            count += int(status == 0)
            assert int(check(m.select("OUTBOX"))[0]) == count
    before = calls()
    (home / "status").write_text("0")
    check(m.store("1", "+FLAGS", "(\\Seen)"))
    check(m.select("Drafts"))
    check(m.uid("COPY", "999", "OUTBOX"))
    assert m.response("COPYUID")[1] == [None]
    check(m.copy("1:2", "OUTBOX"), "NO")
    # MULTIAPPEND with two non-synchronizing literals in one transaction.
    literal = b"{%d+}\r\n" % len(message) + message
    tag = m._new_tag()
    m.send(tag + b" APPEND OUTBOX " + literal + b" " + literal + b"\r\n")
    check(m._command_complete("APPEND", tag), "NO")
    check(m.uid("MOVE", "1", "OUTBOX"), "NO")
    assert int(check(m.select("Drafts"))[0]) == 2
    assert int(check(m.select("OUTBOX"))[0]) == count
    assert calls() == before
    large = message + b"0123456789abcdef\r\n" * 80000
    check(m.append("OUTBOX", None, None, large))
    assert (home / "message").read_bytes().replace(b"\r\n", b"\n") == large.replace(b"\r\n", b"\n")
    assert calls() == before + 1
    # Filing out of OUTBOX must never trigger a second submission.
    check(m.create("Sent"))
    check(m.select("OUTBOX"))
    check(m.uid("MOVE", "1", "Sent"))
    check(m.uid("COPY", "2", "Sent"))
    assert int(check(m.select("Sent"))[0]) == 2
    assert calls() == before + 1
    if os.getenv("TEST_POSTFIX") == "1":
        spool = Path("/var/spool/postfix/maildrop")
        previous = set(spool.iterdir())
        (home / "status").write_text("postfix")
        check(m.append("OUTBOX", None, None, message))
        queued, = set(spool.iterdir()) - previous
        data = subprocess.check_output(["postcat", str(queued)])
        assert b"b@example.invalid" in data and b"Subject: Test" in data and b"body" in data
        print("Verified Postfix maildrop")
    (home.parent / "submit").unlink()
    check(m.append("OUTBOX", None, None, message), "NO")
    print("All checks passed.")
