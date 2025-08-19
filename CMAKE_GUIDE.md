# CMake 构建系统使用指南

## 🏗️ 构建系统升级

项目已从传统的Makefile升级到现代的CMake构建系统，提供了更强大的功能和更好的跨平台支持。

## 📋 快速开始

### 1. 配置构建
```bash
mkdir build
cd build
cmake ..
```

### 2. 编译项目
```bash
# 使用所有CPU核心并行编译
make -j$(nproc)

# 或者直接使用cmake
cmake --build . --parallel
```

## 🎯 可用目标

### 主要程序
- `vblk-server` - 虚拟块设备服务器
- `vblk-cli-short` - 短连接模式客户端
- `vblk-cli-persist` - 长连接模式客户端

### 测试目标
```bash
make test-multi        # 多设备功能测试
make test-reconnect    # 重连恢复测试
make test-connection   # 连接模式对比测试
make test-all          # 运行所有测试
```

### 管理目标
```bash
make clean             # 清理编译文件
make clean-artifacts   # 清理运行时临时文件
make install           # 安装到系统
```

## 🧪 CTest 集成

使用标准的CTest框架运行测试：
```bash
# 运行所有测试
ctest

# 详细输出
ctest --verbose

# 只运行特定测试
ctest -R "MultiDevice"

# 重新运行失败的测试
ctest --rerun-failed --output-on-failure
```

## 📦 打包支持

### 创建发布包
```bash
# 生成TGZ包
make package

# 生成DEB包 (Ubuntu/Debian)
cpack -G DEB

# 生成ZIP包
cpack -G ZIP
```

## 🔧 配置选项

### 构建类型
```bash
# Debug版本 (调试符号，无优化)
cmake -DCMAKE_BUILD_TYPE=Debug ..

# Release版本 (优化，无调试符号)
cmake -DCMAKE_BUILD_TYPE=Release ..
```

### 自定义编译器
```bash
# 使用clang
cmake -DCMAKE_C_COMPILER=clang ..

# 指定编译选项
cmake -DCMAKE_C_FLAGS="-O3 -march=native" ..
```

## 📁 安装路径

默认安装路径：
- 可执行文件: `/usr/local/bin/`
- 脚本: `/usr/local/bin/scripts/`
- 文档: `/usr/local/share/doc/vblk/`

自定义安装路径：
```bash
cmake -DCMAKE_INSTALL_PREFIX=/opt/vblk ..
make install
```

## 🆚 CMake vs Makefile 对比

| 特性 | Makefile | CMake |
|------|----------|-------|
| **跨平台支持** | 有限 | 优秀 |
| **并行编译** | 手动指定 | 自动检测 |
| **依赖管理** | 手动 | 自动 |
| **测试集成** | 无 | CTest内置 |
| **IDE支持** | 有限 | 广泛支持 |
| **打包支持** | 无 | CPack内置 |
| **配置灵活性** | 中等 | 很高 |
| **学习成本** | 低 | 中等 |

## 🎯 CMake的优势

### 1. **现代化构建**
- 自动依赖检测
- 智能增量编译
- 跨平台兼容性

### 2. **测试集成**
- CTest框架集成
- 自动测试发现
- 并行测试执行

### 3. **包管理**
- CPack打包支持
- 多种包格式(DEB, RPM, ZIP等)
- 自动化部署

### 4. **IDE支持**
- Visual Studio
- CLion
- Qt Creator
- VS Code

### 5. **扩展性**
- 模块化配置
- 自定义目标
- 条件编译

## 🚀 推荐工作流

### 开发阶段
```bash
# 一次性配置
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Debug ..

# 日常开发
make -j$(nproc)    # 快速编译
make test-all      # 运行测试
```

### 发布阶段
```bash
# Release构建
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j$(nproc)
ctest              # 完整测试
make package       # 打包发布
```

## 📈 性能提升

使用CMake构建系统的性能提升：
- **并行编译**: 利用多核CPU加速编译
- **增量编译**: 只重编译修改的文件
- **优化选项**: 自动应用最佳编译选项

## 💡 最佳实践

1. **源码外构建**: 始终使用独立的build目录
2. **并行编译**: 使用 `-j$(nproc)` 参数
3. **测试驱动**: 每次修改后运行测试
4. **版本控制**: 将CMakeLists.txt纳入版本控制
5. **文档更新**: 保持构建说明的时效性

---

**总结**: CMake构建系统为vblk项目提供了现代化、标准化的构建体验，大大提升了开发效率和项目的可维护性！
