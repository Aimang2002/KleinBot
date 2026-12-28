# 离线回放的请求导出（评测工具）：只在开着测试的构建里编，不进发布包。
# 装配逻辑放在一个小静态库里，kleinbot_tests 链它做逐字比对的回归测试。
add_library(kleinbot_replay STATIC
    AtReplyDump.cpp
    ReflectionDump.cpp
    ReplayDump.cpp
    ReplayParts.cpp
    SceneClock.cpp)
target_link_libraries(kleinbot_replay PUBLIC kleinbot_core)
target_compile_features(kleinbot_replay PUBLIC cxx_std_17)
# 导出时要把 time() 固定成场景时刻（原因见 SceneClock.h）。没有固定时照旧返回真实时间，
# 所以同样链到这个库的 kleinbot_tests 不受影响
target_link_options(kleinbot_replay INTERFACE "LINKER:--wrap=time")

add_executable(kleinbot_replay_dump main.cpp)
target_link_libraries(kleinbot_replay_dump PRIVATE kleinbot_replay)
