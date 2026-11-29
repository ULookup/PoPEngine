"""将当前 Linux 构建的四个进程、控制适配器、Python 宿主与同一 ABI 的共享库打入镜像。"""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    """从可信任的本机构建制品创建独立 rootfs，镜像不包含工作目录、测试密钥或数据库。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build/linux-gcc")
    parser.add_argument("--image", required=True)
    args = parser.parse_args()
    python = Path("/usr/bin/python3")
    stdlib = Path(subprocess.check_output(
        [python, "-c", "import sysconfig;print(sysconfig.get_path('stdlib'))"], text=True
    ).strip())
    with tempfile.TemporaryDirectory(prefix="pop-image-") as temp:
        context = Path(temp)
        fs = context / "root"

        def copy(source, target):
            dest = fs / str(target).lstrip("/")
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, dest)
            shutil.copymode(source, dest)
            return dest

        executables = [args.build / name for name in
                       ("control", "gateway", "game_worker", "platform",
                        "cluster_store", "cluster_worker")]
        for binary in executables:
            dest = copy(binary, "/opt/pop/bin/" + binary.name)
            subprocess.run(["strip", "--strip-debug", dest], check=True)
        for module in ("worker_node.py", "space_manager.py", "cluster_observe.py",
                       "cluster/control.py"):
            copy(ROOT / "tools" / module, "/opt/pop/tools/" + module)
        copy(python, python)
        shutil.copytree(stdlib, fs / str(stdlib).lstrip("/"),
                        ignore=shutil.ignore_patterns("__pycache__", "site-packages", "dist-packages"))
        libs = {}
        for binary in [python, *executables, *stdlib.glob("lib-dynload/*.so")]:
            linked = subprocess.check_output(["ldd", binary], text=True)
            if "not found" in linked:
                raise RuntimeError(f"制品缺少运行库 {binary}")
            for soname, resolved in re.findall(r"^\s*(?:(\S+) => )?(/\S+) \(", linked, re.M):
                path = Path(resolved)
                destination = ("/opt/pop/lib/" + soname) if soname else resolved
                if destination in libs and libs[destination].resolve() != path.resolve():
                    raise RuntimeError(f"共享库存在两种不兼容的解析 {destination}")
                libs[destination] = path
        for destination, lib in libs.items():
            copy(lib, destination)
        for path in ("/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/openssl.cnf"):
            copy(path, path)
        (fs / "tmp").mkdir(mode=0o777)
        (fs / "tmp").chmod(0o1777)
        shutil.copy(ROOT / "deploy/Dockerfile", context / "Dockerfile")
        subprocess.run(["docker", "build", "-t", args.image, context], check=True)


if __name__ == "__main__":
    main()
