# CMake generated Testfile for 
# Source directory: /home/qzq/test
# Build directory: /home/qzq/test/build
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(MultiDeviceTest "/home/qzq/test/scripts/test_multi.sh")
set_tests_properties(MultiDeviceTest PROPERTIES  LABELS "integration" TIMEOUT "60" WORKING_DIRECTORY "/home/qzq/test" _BACKTRACE_TRIPLES "/home/qzq/test/CMakeLists.txt;144;add_test;/home/qzq/test/CMakeLists.txt;0;")
add_test(ReconnectRecoveryTest "/home/qzq/test/scripts/test_reconnect_recovery.sh")
set_tests_properties(ReconnectRecoveryTest PROPERTIES  LABELS "integration" TIMEOUT "60" WORKING_DIRECTORY "/home/qzq/test" _BACKTRACE_TRIPLES "/home/qzq/test/CMakeLists.txt;149;add_test;/home/qzq/test/CMakeLists.txt;0;")
add_test(ConnectionComparisonTest "/home/qzq/test/scripts/test_connection_comparison.sh")
set_tests_properties(ConnectionComparisonTest PROPERTIES  LABELS "integration" TIMEOUT "60" WORKING_DIRECTORY "/home/qzq/test" _BACKTRACE_TRIPLES "/home/qzq/test/CMakeLists.txt;154;add_test;/home/qzq/test/CMakeLists.txt;0;")
