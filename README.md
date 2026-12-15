# gflags

用于定义和解析 C++ 命令行参数。此版本基于 gflags 2.3.0（`bdda022`），使用 CMake 构建。

## 构建和测试

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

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
