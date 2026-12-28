# GameTransport 默认实现的构建依赖

只有选用默认 `GameTransport` 或开启 `MAHO_TEST_GAME_TRANSPORT` 的宿主才需要这套依赖。详见[构建接线](CMakeLists.txt)。

| 依赖 | 本次选择 | 来源与许可 |
|---|---|---|
| GameNetworkingSockets | `27706bd740db333167f4c6b7f7bf7723479f8aaa`，静态库，关闭 ICE、WebRTC、工具与样例 | [Valve，BSD-3-Clause](https://github.com/ValveSoftware/GameNetworkingSockets/blob/27706bd740db333167f4c6b7f7bf7723479f8aaa/LICENSE) |
| Protobuf | [v37.1](https://github.com/protocolbuffers/protobuf/releases/tag/v37.1)，宿主 `protoc 37.1` 配套目标端 C++ 运行库 `7.37.1` | [BSD-3-Clause](https://github.com/protocolbuffers/protobuf/blob/v37.1/LICENSE) |
| Abseil | `20250814.1`，采用 [Protobuf 指定的版本](https://github.com/protocolbuffers/protobuf/blob/v37.1/cmake/dependencies.cmake) | [Apache-2.0](https://github.com/abseil/abseil-cpp/blob/20250814.1/LICENSE) |
| utf8_range | Protobuf v37.1 发布包内的版本 | [MIT](https://github.com/protocolbuffers/protobuf/blob/v37.1/third_party/utf8_range/LICENSE) |
| 加密后端 | Windows 使用系统 BCrypt。其他平台需另备目标平台的 OpenSSL，配置时可用 `OPENSSL_ROOT_DIR` 指定 | [OpenSSL 按实际版本核对许可](https://openssl-library.org/source/license/index.html) |

## Windows x64 复现

在 VS 2022 x64 开发者 PowerShell 中进入 Maho 仓库根目录。准备 CMake 3.25+、Ninja、Git 和 Windows SDK。[BuildProtobuf.cmake](BuildProtobuf.cmake) 用 Ninja 最多四路并行构建 Release 静态库。Development 配套 `/MD`，Shipping 配套 `/MT`。Windows 直接校验并使用官方宿主编译器，避免 MSVC 19.38 编译工具内部的 C23 初始化语法。两套实际链接的运行库均从源码构建。

```powershell
$script = "Plugins/Network/Private/GameNetworkingSockets/BuildProtobuf.cmake"
foreach ($config in "Development", "Shipping") {
    cmake "-DCONFIGURATION=$config" -P $script
    if ($LASTEXITCODE) { throw "Protobuf $config" }

    $runtime = if ($config -eq "Development") { "md" } else { "mt" }
    $sdk = (Resolve-Path "Build/Network/gns-deps/v37/$runtime").Path
    $preset = "windows-" + $config.ToLowerInvariant()
    cmake --preset $preset -DBUILD_TESTING=ON -DMAHO_TEST_GAME_TRANSPORT=ON `
        "-DCMAKE_PREFIX_PATH=$sdk" "-DProtobuf_DIR=$sdk/lib/cmake/protobuf" `
        "-DProtobuf_PROTOC_EXECUTABLE=$sdk/bin/protoc.exe"
    if ($LASTEXITCODE) { throw "Configure $preset" }
    cmake --build --preset $preset --parallel 4 --target `
        MahoGameTransportTests MahoGameTransportReplicationTests MahoImpairedReplicationTests
    if ($LASTEXITCODE) { throw "Build $preset" }
    ctest --preset $preset -R GameTransport --output-on-failure --no-tests=error
    if ($LASTEXITCODE) { throw "CTest $preset" }
}
```

## 缓存和兼容性

- 脚本默认在 `Build/Network/gns-deps/v37` 内工作，可用 `-DROOT=<目录>` 覆盖，配置时同步调整 SDK 路径。该目录下的 `md/` 或 `mt/` 包含 `bin/`、`include/`、`lib/` 和 `licenses/`。两种配置共用下载目录，按顺序执行。
- 离线构建可预置 `protobuf-37.1.tar.gz`、`abseil-cpp-20250814.1.tar.gz` 和 Windows 所需的 `protoc-37.1-win64.zip`。脚本校验 SHA-256。GNS 源码另由 Maho 取用，可在 `.cache/deps/GameNetworkingSockets/` 预置表中提交，也可设置 `FETCHCONTENT_SOURCE_DIR_MAHO_GNS` 指向该版本的源码。使用本地源码覆盖时自行核对版本。
- GNS 和直接编译 `.pb.cc` 的目标需匹配运行库的 C++ 标准与 CRT。本次使用 C++17。MSVC 下混用 C++20 生成代码和 C++17 运行库会导致 `fixed_address_empty_string` 链接错误。更新版本时用新的依赖及宿主构建目录，重新生成全部消息代码。
- 每个实现私有静态链接 Protobuf，避免卸载后共享注册表残留描述符。非 Windows 原生构建启用 PIC。交叉编译时另备目标架构的静态库和可在构建机运行的同版本 `protoc`。该脚本仅构建本机依赖。

## 分发清单

脚本将 Protobuf、Abseil、utf8_range 的许可文件归档到 SDK 的 `licenses/`。发布前将这些文件、GNS 源码根目录的 `LICENSE` 和实际打包的其余依赖许可随产品一起提供，保留版权、授权条件与免责声明。分发修改过的 Apache-2.0 文件时注明修改，并保留适用的归属和 NOTICE 信息。系统库、外部预装库及上游内含代码按实际交付范围核对。构建脚本仅归档依赖许可，发布包由项目负责收集。
