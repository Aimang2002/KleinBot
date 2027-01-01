# 离线回放的请求导出（评测工具）：只在开着测试的构建里编，不进发布包。
# 装配逻辑放在一个小静态库里，kleinbot_tests 链它做逐字比对的回归测试。
add_library(kleinbot_replay STATIC
    AtReplyDump.cpp
    PrivateReplyDump.cpp
    ReflectionDump.cpp
    ReplayDump.cpp
    ReplayParts.cpp
    ReplyStage.cpp
    SelfDraft.cpp
    SelfMaterialExport.cpp)
kleinbot_enable_warnings(kleinbot_replay)
target_link_libraries(kleinbot_replay PUBLIC kleinbot_core)
target_compile_features(kleinbot_replay PUBLIC cxx_std_17)

add_executable(kleinbot_replay_dump main.cpp)
kleinbot_enable_warnings(kleinbot_replay_dump)
target_link_libraries(kleinbot_replay_dump PRIVATE kleinbot_replay)
