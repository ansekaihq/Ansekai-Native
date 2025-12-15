# ngtcp2 and nghttp3 both make a target named check, one build can't hold two
file(READ "${FILE}" text)
string(REPLACE [=[add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})]=] "" text "${text}")
file(WRITE "${FILE}" "${text}")
