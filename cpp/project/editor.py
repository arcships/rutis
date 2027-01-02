"""Use a running trusted rutis-project dev --project --stdio host, one writer per pipe."""
import re


class EditError(RuntimeError):
    """The host rejected a command. A rejected edit leaves the revision unchanged."""


def quote(text):
    if "\0" in text or "\r" in text:
        raise ValueError("Use LF source text without NUL")
    return text.replace("\\", "\\\\").replace("\t", "\\t").replace("\n", "\\n")


def unquote(text):
    escapes = {"n": "\n", "t": "\t", "\\": "\\"}
    return re.sub(r"\\(.)", lambda m: escapes[m[1]], text)


class Editor:
    """Synchronous commands over the host's UTF-8 text streams after its startup reply."""

    def __init__(self, send, receive, *, durable=False, on_log=None):
        self.send = send
        self.receive = receive
        self.durable = durable
        self.on_log = on_log
        self.versions = {}

    def _exchange(self, *fields):
        if any(any(ch in field for ch in "\t\r\n\0") for field in fields):
            raise ValueError("Invalid field")
        line = "\t".join(fields)
        if len(line.encode("utf-8")) > 4*1024*1024:
            raise ValueError("Command exceeds 4 MiB")
        self.send.write(line+"\n")
        self.send.flush()
        while True:
            response = self.receive.readline()
            if not response:
                raise EOFError("Rutis closed the editor channel")
            response = response.rstrip("\r\n")
            if response.startswith(("@error ", "project rejected buffered=1 ")):
                raise EditError(response)
            if response.startswith(("@", "project applied buffered=1 ")):
                return response
            if response.startswith("rutis> "):
                raise RuntimeError("Read outstanding service responses before editing")
            if self.on_log:
                self.on_log(response)

    def open(self, path):
        """Acquire the file for writing and return its normalized resident source."""
        response = self._exchange("@open-durable" if self.durable else "@open", path)
        tag, version, source = response.split("\t", 2)
        if tag != "@source":
            raise RuntimeError(response)
        self.versions[path] = int(version)
        return unquote(source)

    def edit(self, path, *changes, version=None):
        """Replace unique (old, new) source fragments in order as a single revision."""
        if version is None:
            version = self.versions[path]
        fields = [quote(part) for old, new in changes for part in (old, new)]
        response = self._exchange("@edit", path, str(version), *fields)
        match = re.match(r"^project applied buffered=1 revision=(\d+) ", response)
        if not match:
            raise RuntimeError(response)
        self.versions[path] = int(match[1])
        return response

    def flush(self, path):
        if self._exchange("@flush", path, str(self.versions[path])) != "@flushed":
            raise RuntimeError("Missing flush acknowledgement")

    def close(self, path):
        if self._exchange("@close", path, str(self.versions[path])) != "@closed":
            raise RuntimeError("Missing close acknowledgement")
        del self.versions[path]

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        for path in list(self.versions):
            self.close(path)
