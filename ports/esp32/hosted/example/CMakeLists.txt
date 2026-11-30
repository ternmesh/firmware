# The smallest firmware that hosts a node (../tern_node): it starts the node on a task, connects
# to it as an application would, and checks that a HELLO is answered with INFO. CI builds it; on a
# T-Deck it prints "tern hosted: N checks, 0 failed".
#
#   . $IDF_PATH/export.sh
#   idf.py set-target esp32s3 build
#   idf.py -p /dev/ttyACM0 flash monitor
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../tern_node)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tern-hosted-example)
