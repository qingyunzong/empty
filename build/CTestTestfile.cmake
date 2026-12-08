# CMake generated Testfile for 
# Source directory: /home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2
# Build directory: /home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/build
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(sqlite3_recovery_tests "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/build/sqlite3_recovery_tests")
set_tests_properties(sqlite3_recovery_tests PROPERTIES  _BACKTRACE_TRIPLES "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/CMakeLists.txt;57;add_test;/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/CMakeLists.txt;0;")
add_test(sqlite3_recovery_bench_100mb "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/build/sqlite3_recovery_bench" "--size-mib" "100" "--require-ms" "200")
set_tests_properties(sqlite3_recovery_bench_100mb PROPERTIES  LABELS "performance" _BACKTRACE_TRIPLES "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/CMakeLists.txt;70;add_test;/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/CMakeLists.txt;0;")
add_test(sqlite3_recovery_fuzz "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/build/sqlite3_recovery_fuzz" "--iterations" "1500" "--seed" "0x5eed")
set_tests_properties(sqlite3_recovery_fuzz PROPERTIES  _BACKTRACE_TRIPLES "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/CMakeLists.txt;84;add_test;/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261209/uid-49152/workspace-2/CMakeLists.txt;0;")
