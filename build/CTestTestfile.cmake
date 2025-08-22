# CMake generated Testfile for 
# Source directory: /home/qzq/code/vbk
# Build directory: /home/qzq/code/vbk/build
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(MultiDeviceTest "/home/qzq/code/vbk/scripts/test_multi.sh")
set_tests_properties(MultiDeviceTest PROPERTIES  LABELS "integration" TIMEOUT "60" WORKING_DIRECTORY "/home/qzq/code/vbk" _BACKTRACE_TRIPLES "/home/qzq/code/vbk/CMakeLists.txt;135;add_test;/home/qzq/code/vbk/CMakeLists.txt;0;")
add_test(ReconnectRecoveryTest "/home/qzq/code/vbk/scripts/test_reconnect_recovery.sh")
set_tests_properties(ReconnectRecoveryTest PROPERTIES  LABELS "integration" TIMEOUT "60" WORKING_DIRECTORY "/home/qzq/code/vbk" _BACKTRACE_TRIPLES "/home/qzq/code/vbk/CMakeLists.txt;140;add_test;/home/qzq/code/vbk/CMakeLists.txt;0;")
add_test(ConnectionComparisonTest "/home/qzq/code/vbk/scripts/test_connection_comparison.sh")
set_tests_properties(ConnectionComparisonTest PROPERTIES  LABELS "integration" TIMEOUT "60" WORKING_DIRECTORY "/home/qzq/code/vbk" _BACKTRACE_TRIPLES "/home/qzq/code/vbk/CMakeLists.txt;145;add_test;/home/qzq/code/vbk/CMakeLists.txt;0;")
