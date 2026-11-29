# 为 Platform 的账号口令校验和票据生成装配 libargon2、OpenSSL。
find_package(unofficial-argon2 CONFIG QUIET)
add_library(pop_auth_credentials credentials.cc)
target_include_directories(pop_auth_credentials PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(pop_auth_credentials PRIVATE OpenSSL::Crypto)
if(TARGET unofficial::argon2::libargon2)
  target_link_libraries(pop_auth_credentials PRIVATE unofficial::argon2::libargon2)
else()
  find_path(POP_ARGON2_INCLUDE_DIR argon2.h REQUIRED)
  find_library(POP_ARGON2_LIBRARY argon2 REQUIRED)
  target_include_directories(pop_auth_credentials PRIVATE "${POP_ARGON2_INCLUDE_DIR}")
  target_link_libraries(pop_auth_credentials PRIVATE "${POP_ARGON2_LIBRARY}")
endif()

if(POP_BUILD_SESSIONS)
  find_path(POP_SESSION_MYSQL_INCLUDE mysql.h PATH_SUFFIXES mysql REQUIRED)
  find_library(POP_SESSION_MYSQL_LIBRARY mysqlclient REQUIRED)
  find_path(REDIS_PLUS_PLUS_INCLUDE_DIR sw/redis++/redis++.h REQUIRED)
  find_library(REDIS_PLUS_PLUS_LIBRARY NAMES redis++ REQUIRED)
  find_path(HIREDIS_INCLUDE_DIR hiredis/hiredis.h REQUIRED)
  find_library(HIREDIS_LIBRARY NAMES hiredis REQUIRED)
  add_library(pop_session_mysql
    "${PROJECT_SOURCE_DIR}/storage/session_mysql.cc"
    "${PROJECT_SOURCE_DIR}/storage/tables/account_character.cc")
  target_include_directories(pop_session_mysql PUBLIC "${PROJECT_SOURCE_DIR}"
    "${POP_SESSION_MYSQL_INCLUDE}")
  target_link_libraries(pop_session_mysql PUBLIC "${POP_SESSION_MYSQL_LIBRARY}")

  add_library(pop_auth_backend auth_backend.cc auth_http.cc
    "${PROJECT_SOURCE_DIR}/storage/tables/account.cc"
    "${PROJECT_SOURCE_DIR}/storage/tables/auth_ticket_consumption.cc")
  target_include_directories(pop_auth_backend PUBLIC "${PROJECT_SOURCE_DIR}"
    PRIVATE "${REDIS_PLUS_PLUS_INCLUDE_DIR}" "${HIREDIS_INCLUDE_DIR}")
  target_link_libraries(pop_auth_backend PRIVATE pop_auth_credentials
    pop_session_mysql "${REDIS_PLUS_PLUS_LIBRARY}" "${HIREDIS_LIBRARY}")
endif()

if(BUILD_TESTING)
  add_executable(auth_credentials_test "${PROJECT_SOURCE_DIR}/tests/auth_credentials_test.cc")
  target_link_libraries(auth_credentials_test PRIVATE pop_auth_credentials)
  add_test(NAME AuthCredentials COMMAND auth_credentials_test)
endif()
