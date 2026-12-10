# CMake generated Testfile for 
# Source directory: /home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace
# Build directory: /home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/build-test
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test([=[psdb_tests]=] "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/build-test/psdb_tests")
set_tests_properties([=[psdb_tests]=] PROPERTIES  _BACKTRACE_TRIPLES "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/CMakeLists.txt;71;add_test;/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/CMakeLists.txt;0;")
add_test([=[psdb_mutation]=] "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/build-test/psdb_tests" "--mutation-bytes" "0" "--iterations" "20000")
set_tests_properties([=[psdb_mutation]=] PROPERTIES  _BACKTRACE_TRIPLES "/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/CMakeLists.txt;73;add_test;/home/delin/.local/share/gsb-workbench/pointwise-202611/formal-infrastructure-20261211/uid-75479/workspace/CMakeLists.txt;0;")
