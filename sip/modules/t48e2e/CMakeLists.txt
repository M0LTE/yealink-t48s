# SPDX-License-Identifier: AGPL-3.0-or-later
# Built into baresip by sip/build.sh (APP_MODULES_DIR=sip/modules).
project(t48e2e)

set(SRCS t48e2e.c sas.c keys.c)

if(STATIC)
    add_library(${PROJECT_NAME} OBJECT ${SRCS})
else()
    add_library(${PROJECT_NAME} MODULE ${SRCS})
endif()

# the test hooks of sip/test/e2e-test.sh: the PC's build only (sip/build.sh)
if(T48E2E_TEST)
    target_compile_definitions(${PROJECT_NAME} PRIVATE T48E2E_TEST)
endif()
