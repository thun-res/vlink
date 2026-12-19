# meta-vlink

面向 Yocto Project 5.0（Scarthgap）的 VLink 2.5.1 层。可单独使用，BitBake 按版本标签获取 VLink 源码，补丁随对应配方放在 `files/` 目录中。

## 构建

在已初始化的 Poky 构建环境中，选择支持 `qemu-usermode` 的机器（如 `qemux86-64`），添加同一发行系列的 `meta-oe` 和本层。

```sh
bitbake-layers add-layer /path/to/meta-openembedded/meta-oe
bitbake-layers add-layer /path/to/meta-vlink
bitbake vlink
```

在 `conf/local.conf` 中加入以下配置，再构建目标镜像。

```bitbake
IMAGE_INSTALL:append = " vlink"
```

需要示例程序时，将 `vlink-examples` 加入 `IMAGE_INSTALL`。

## 依赖与验证

- `recipes-connectivity/` 提供 VLink 和传输依赖，Asio、TinyXML2 由 `meta-oe` 提供。
- `recipes-devtools/` 提供 Protobuf 3.21.12 和 FlatBuffers 25.12.19。VLink 工具动态链接这两个库。添加本层会影响同一构建中其他配方的版本选择。

在目标机执行 `vlink-info -l`，确认包含 `intra`、`shm`、`dds`、`ddsc` 和 `someip`。执行 `vlink-check test` 验证通信。

未运行 RouDi 时，`vlink-check test` 会启动内置 RouDi。在 `qemux86-64` 上实测需约 196 MiB 共享内存。测试前用 `df -h /dev/shm` 检查可用空间，建议预留 256 MiB。

## 许可证

本层的 VLink 原创内容采用 [Apache-2.0](LICENSE)。[Protobuf 配方](recipes-devtools/protobuf/) 和 [FlatBuffers 配方](recipes-devtools/flatbuffers/) 来自 OpenEmbedded 的 [mickledore](https://github.com/openembedded/meta-openembedded/tree/mickledore/meta-oe/recipes-devtools/protobuf) 和 [master](https://github.com/openembedded/meta-openembedded/tree/master/meta-oe/recipes-devtools/flatbuffers) 分支，沿用 [MIT](recipes-devtools/COPYING.MIT)。

各软件包的许可证和校验值见对应配方的 `LICENSE` 和 `LIC_FILES_CHKSUM`。构建后可在 `tmp/deploy/licenses/` 查看 Yocto 收集的许可证文本。
