# 使用 package.py 收集的 Linux 运行时闭包，进程以无特权数字身份启动。
FROM scratch
COPY root /
ENV PATH=/opt/pop/bin:/usr/bin LD_LIBRARY_PATH=/opt/pop/lib PYTHONHOME=/usr PYTHONDONTWRITEBYTECODE=1 AWS_EC2_METADATA_DISABLED=true
USER 65532:65532
WORKDIR /opt/pop
