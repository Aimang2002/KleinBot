# 命令行对话（kleinbot_console）：只在开着测试的构建里编，不进发布包。
# 它不接任何 QQ 的东西，tests/console_symbols_test.py 对着编出来的程序查
add_executable(kleinbot_console main.cpp)
kleinbot_enable_warnings(kleinbot_console)
target_link_libraries(kleinbot_console PRIVATE kleinbot_core)
target_compile_features(kleinbot_console PRIVATE cxx_std_17)
