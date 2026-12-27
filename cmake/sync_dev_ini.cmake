# Copies the game folder's pbh_rollback.ini to tools/pbh_rollback.dev.ini (the ini used for development runs),
# when it exists and differs. Run on every build by the sync_dev_ini target.
if(EXISTS "${SRC}")
  execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SRC}" "${DST}")
endif()
