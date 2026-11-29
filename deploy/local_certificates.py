"""为本地开发部署和隔离网络测试签发仅一天有效的 CA 与服务证书。"""

from pathlib import Path
import subprocess


def issue_certificates(directory, names):
    """签发短期测试 CA 与各服务身份，可用同一身份测试双向 TLS。"""
    root = Path(directory)

    def openssl(*args):
        subprocess.run(
            ["openssl", *args], cwd=root, check=True, capture_output=True,
            timeout=10,
        )

    openssl(
        "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
        "-subj", "/CN=PopEngine test CA", "-addext",
        "basicConstraints=critical,CA:TRUE", "-addext",
        "keyUsage=critical,keyCertSign", "-keyout", "ca.key", "-out", "ca.crt",
    )
    for serial, name in enumerate(names, start=2):
        openssl(
            "req", "-new", "-newkey", "rsa:2048", "-nodes",
            "-subj", f"/CN={name}", "-keyout", f"{name}.key",
            "-out", f"{name}.csr",
        )
        san = f"DNS:{name}"
        if name == "localhost":
            san += ",IP:127.0.0.1"
        (root / "leaf.ext").write_text(
            "basicConstraints=critical,CA:FALSE\n"
            "keyUsage=critical,digitalSignature,keyEncipherment\n"
            "extendedKeyUsage=serverAuth,clientAuth\n"
            f"subjectAltName={san}\n"
        )
        openssl(
            "x509", "-req", "-days", "1", "-in", f"{name}.csr",
            "-CA", "ca.crt", "-CAkey", "ca.key", "-set_serial", str(serial),
            "-extfile", "leaf.ext", "-out", f"{name}.crt",
        )
