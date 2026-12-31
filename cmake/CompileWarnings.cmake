# 我们自己的目标用哪些编译警告，只在这里定义。第三方代码不调用这个函数，
# 它们的头文件以 SYSTEM 方式引入（cmake/Dependencies.cmake），也不报

# 默认关：换一个编译器版本就可能多出几条警告，不该让别人因此编不过。
# 只在 CI 的 linux-debug 与 linux-release 里打开，编译器固定，新增的警告在那里拦下
option(KLEINBOT_WARNINGS_AS_ERRORS "Treat compiler warnings in KleinBot's own code as errors" OFF)

function(kleinbot_enable_warnings target)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        return()
    endif()
    # 关掉 missing-field-initializers：我们习惯用 {前几项} 建一个结构体、其余取默认值，
    # 这类写法有几百处。没写出来的字段取它声明时的默认值，没有默认值的按零初始化，结果是确定的
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    if(KLEINBOT_WARNINGS_AS_ERRORS)
        target_compile_options(${target} PRIVATE -Werror)
    endif()
endfunction()
