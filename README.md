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

## 使用已安装的库

若要通过 `find_package` 使用同名目标，需先启用目标命名空间。

```cmake
set(GFLAGS_USE_TARGET_NAMESPACE ON)
find_package(gflags CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE gflags::gflags)
```

[使用文档](https://gflags.github.io/gflags/) · [许可证](COPYING.txt)
