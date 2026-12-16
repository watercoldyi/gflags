# gflags

用于定义和解析 C++ 命令行参数。此版本基于 gflags 2.3.0（`bdda022`），使用 CMake 构建。

## 构建和测试

需要 CMake 3.10 或更高版本和支持 C++17 的编译器及标准库。链接 gflags 的 CMake 目标会自动继承 C++17 要求。

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

## 命令行帮助

- `-h`、`-help` 和 `--help` 按名称列出应用参数，隐藏源码路径和当前值。应用已定义 `h` 时，`-h` 仍按应用定义解析。
- `--helpfull` 按源文件列出全部参数，包括 gflags 内置参数和已修改的当前值。
- `--version` 显示版本信息。

以上帮助和版本命令正常输出后返回 `0`。

## 作为子目录引入

```cmake
add_subdirectory(gflags)
target_link_libraries(my_app PRIVATE gflags::gflags)
```

将 `my_app` 替换为已有的可执行文件或库目标。作为子目录时，默认构建单线程静态库。

如果多个线程需要动态读写参数，请在 `add_subdirectory` 前指定线程安全版本。

```cmake
set(GFLAGS_BUILD_gflags_LIB ON)
set(GFLAGS_BUILD_gflags_nothreads_LIB OFF)
```

## 运行时读写参数

启动时解析、之后只读的参数可以直接读取 `FLAGS_xxx`。对于运行时还会修改的参数，在线程安全版本中使用 `GetFlag` 和 `SetFlag`。

```cpp
DEFINE_int32(timeout, 30, "Request timeout in seconds");
DEFINE_string(log_level, "info", "Log level");

bool EnableDebug() {
    return gflags::SetFlag(&FLAGS_log_level, "debug");
}

void Run() {
    auto timeout = gflags::GetFlag(FLAGS_timeout);
    auto level = gflags::GetFlag(FLAGS_log_level);
}
```

- `GetFlag` 只接受已注册的参数，返回值副本，包括 `std::string`。
- `SetFlag` 要求值与参数类型一致，字符串参数也接受 C 字符串。设置成功返回 `true`，未注册或校验失败时返回 `false`，原值不变。设置当前值不会更改默认值。
- 按名称访问可用 `GetCommandLineOption` 和 `SetCommandLineOption`。这两个接口与类型化接口共用同一把锁。`flagfile`、`fromenv` 和 `tryfromenv` 会触发额外解析，`SetFlag` 拒绝写入，请使用 `SetCommandLineOption`。
- 存在并发写入时，所有线程都应通过上述接口访问该参数。直接读写 `FLAGS_xxx` 不会加锁。单线程版 `gflags_nothreads` 不提供并发保护。

## 字符串参数与生命周期

在其他源文件中使用字符串参数时，将 `DECLARE_string(name)` 放在读取它的全局对象之前。声明和定义会共用同一个初始化函数，默认值只求值一次。默认值表达式应避免依赖其他源文件中尚未初始化的全局对象。

升级到此版本时，请一起重新编译定义和声明字符串参数的模块，并确保链接了对应的定义。只声明未使用的字符串参数也会引用初始化函数。

程序退出时会自动清理注册表。若要主动调用 `ShutDownCommandLineFlags()`，应先停止所有使用参数的线程。重复调用会保持注册表为空。

## 使用已安装的库

默认安装后，`find_package` 也提供 `gflags::gflags` 目标。

```cmake
find_package(gflags CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE gflags::gflags)
```

[使用文档](https://gflags.github.io/gflags/) · [BSD-3-Clause 许可证](LICENSE)
