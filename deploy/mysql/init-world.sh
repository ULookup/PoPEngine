# 由 MySQL 官方镜像在首次建库时加载，使用与命令行安装相同的清单和路径。
(
  cd /opt/pop
  docker_process_sql --batch --skip-comments < storage/cluster.sql
)
