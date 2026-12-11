-- 按依赖顺序安装世界分片的表、查询视图与控制过程。请从仓库根目录以 mysql 批处理执行。

SOURCE storage/tables/control_guard.sql
SOURCE storage/tables/space_guard.sql
SOURCE storage/tables/space_transfer.sql
SOURCE storage/tables/avatar_transfer.sql
SOURCE storage/tables/space_release.sql
SOURCE storage/views/cluster_owner.sql
SOURCE storage/views/cluster_transfer.sql
SOURCE storage/views/cluster_release.sql
SOURCE storage/procedures/pop_cluster_command.sql
