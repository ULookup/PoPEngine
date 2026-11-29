"""为本地隔离 Compose 项目生成短期服务身份和随机凭据。"""

import argparse
import os
from pathlib import Path
import secrets
import shutil
import tempfile
import uuid

from local_certificates import issue_certificates


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    root = args.directory.resolve()
    root.mkdir(mode=0o700, parents=True, exist_ok=False)
    os.umask(0o077)
    variables = dict(COMPOSE_PROJECT_NAME="pop-" + uuid.uuid4().hex[:12],
                     POP_LOCAL_DIR=str(root), POP_DB_ROOT_PASSWORD=secrets.token_hex(24),
                     POP_DB_PASSWORD=secrets.token_hex(24), POP_S3_SECRET=secrets.token_hex(24),
                     POP_GRAFANA_PASSWORD=secrets.token_hex(20), POP_DATA_SECRET=secrets.token_hex(24))
    if "'" in str(root) or "\n" in str(root):
        raise ValueError("本地目录名不能包含单引号或换行")
    (root / ".env").write_text("".join(f"{k}='{v}'\n" for k, v in variables.items()))
    redis = root / "redis.conf"
    secret = variables["POP_DATA_SECRET"]
    redis.write_text(f"bind 0.0.0.0\ncluster-enabled yes\ncluster-node-timeout 5000\n"
                     f"requirepass {secret}\nmasterauth {secret}\n")
    redis.chmod(0o444)
    with tempfile.TemporaryDirectory(dir=root) as private_ca:
        issuer = Path(private_ca)
        names = ["worker", "coordinator", "gateway"]
        issue_certificates(issuer, names)
        for name in names:
            target = root / name
            target.mkdir()
            target.chmod(0o755)
            for src, dest in (("ca.crt", "ca.crt"), (name + ".crt", "tls.crt"),
                              (name + ".key", "tls.key")):
                path = target / dest
                shutil.copyfile(issuer / src, path)
                # 父目录仅当前用户可遍历。挂载后数字 UID 65532 只读取本角色的私钥。
                path.chmod(0o444)

if __name__ == "__main__":
    main()
