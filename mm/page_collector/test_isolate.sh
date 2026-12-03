#! /usr/bin/env bash

params="$@"

CG_NAME="isolate.slice"
CG="/sys/fs/cgroup/$CG_NAME"

# Configuring cgroup
mkdir "$CG"
echo "1G" >"$CG/memory.max"
echo "0" >"$CG/memory.swap.max"

bash -c "
  echo \$\$ >> $CG/cgroup.procs

  ./test.sh --isolate $CG_NAME $params
"

rmdir "$CG"
