"""Exercise the benchmark server during a GCC profile-guided build."""

import gzip
import http.client
import json
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import time


def exercise(server):
    plain = http.client.HTTPConnection("127.0.0.1", 8080, timeout=5)
    tls = http.client.HTTPSConnection("127.0.0.1", 8081, timeout=5,
                                      context=ssl._create_unverified_context())
    try:
        deadline = time.monotonic() + 10
        while True:
            try:
                plain.connect()
                break
            except ConnectionRefusedError:
                if server.poll() is not None or time.monotonic() > deadline:
                    raise
                time.sleep(0.02)
        for n in range(300):
            a, b = n % 71, n % 83
            path = f"/baseline11?a={a}&b={b}"
            for method, body in (("GET", None), ("POST", b"4"), ("POST", [b"4"])):
                plain.request(method, path, body, encode_chunked=isinstance(body, list))
                if int(plain.getresponse().read()) != a + b + (4 if body else 0):
                    raise ValueError("wrong sum")
            count = n % 50 + 1
            path = f"/json/{count}?m={n % 9 + 1}"
            plain.request("GET", path, headers={"Accept-Encoding": "gzip"})
            tls.request("GET", path)
            expected = gzip.decompress(plain.getresponse().read())
            if tls.getresponse().read() != expected:
                raise ValueError("different JSON responses")
            doc = {"values": [n, a, b], "data": json.loads(expected)}
            plain.request("POST", f"/json?k={n}", json.dumps(doc),
                          {"Content-Type": "application/json"})
            if json.loads(plain.getresponse().read())["data"]["count"] != count:
                raise ValueError("wrong document")
            if n % 4 == 0:
                echo = bytes([a]) * 10240
                tls.request("POST", "/echo", echo)
                if tls.getresponse().read() != echo:
                    raise ValueError("wrong echo")
            if n % 10 == 0:
                plain.request("GET", "/delay/1")
                if plain.getresponse().read() != b"1":
                    raise ValueError("wrong delay")
                plain.close()
    finally:
        plain.close()
        tls.close()


def main():
    with tempfile.TemporaryDirectory() as temp:
        data = Path(temp) / "dataset.json"
        key = Path(temp) / "server.key"
        cert = Path(temp) / "server.crt"
        data.write_text(json.dumps([
            dict(id=i, name=f"Item {i}", category="tools", price=i + 10,
                 quantity=5, active=bool(i % 2), tags=["red", f"tag-{i}"],
                 rating=dict(score=4, count=i)) for i in range(1, 51)
        ]))
        subprocess.run(["openssl", "req", "-newkey", "ec", "-pkeyopt",
                        "ec_paramgen_curve:prime256v1", "-x509", "-nodes",
                        "-subj", "/CN=localhost", "-keyout", key, "-out", cert],
                       check=True)
        env = dict(os.environ, DATASET_PATH=str(data), TLS_CERT=str(cert),
                   TLS_KEY=str(key), CINATRA_THREADS="1")
        with subprocess.Popen([sys.argv[1]], env=env) as server:
            try:
                exercise(server)
            finally:
                server.terminate()
                if server.wait(timeout=15):
                    raise RuntimeError("server failed to save the profile")


if __name__ == "__main__":
    main()
