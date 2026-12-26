# 连接生命周期命令的 CLI 帮助文案（方案 §12.4，变更 2.1）：
# --help 必须成功退出并列出 connect/disconnect/reconnect/endpoint，
# endpoint 的说明必须带上「仅断开（未连接）状态可修改」约束，
# 同时说明启动不自动连接（由 F9 / connect 手动发起）。
execute_process(
  COMMAND "${XCP_MASTER}" --help
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 20)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "xcp_master --help 应以 0 退出: ${result}; ${error}")
endif()
set(help_text "${output}\n${error}")
foreach(expected IN ITEMS "connect" "disconnect" "reconnect" "endpoint")
  string(FIND "${help_text}" "${expected}" position)
  if(position EQUAL -1)
    message(FATAL_ERROR "--help 缺少连接生命周期说明「${expected}」: ${help_text}")
  endif()
endforeach()
string(FIND "${help_text}"
  "endpoint can only be changed while disconnected" position)
if(position EQUAL -1)
  message(FATAL_ERROR
    "--help 未注明 endpoint 仅未连接时可改的约束: ${help_text}")
endif()
string(FIND "${help_text}" "Startup does not connect" position)
if(position EQUAL -1)
  message(FATAL_ERROR "--help 未说明启动不自动连接: ${help_text}")
endif()
