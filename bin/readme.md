## 测试环境

Win11 24H2

## 使用方法

探测程序有两种模式, 通过命令行参数确定,

`maze_probe_usermode.exe native` 将使用泄露的信道进行探测, 由于泄露的信道不足, 无法成功绘制完整地图

`maze_probe_usermode.exe bridge`将使用驱动层每次进行移动操作后的结果来进行地图探测, 可以进行地图绘制

执行探测程序前需要确保驱动程序已经装载, 并且三环应用也要启动, 使用`bridge`模式还需要:

1. 启用物理机与调试机之间的共享文件夹, 将主机上的共享文件夹命名为`maze_bridge`, 在其中创建一个文件`maze_leak.txt`, 在虚拟机的C盘根目录下创建共享文件夹的软连接:`mklink /D C:\maze_bridge "\\vmware-host\Shared Folders\maze_bridge"`
2. 安装驱动, 安装完驱动后在WinDBG中执行以下脚本:

```
r @$t0 = Base of ShadowGate.sys
bc *
.logclose
.shell cmd /c type nul > Path_to\maze_bridge\maze_leak.txt
.logopen Path_to\maze_bridge\maze_leak.txt
bp @$t0+317607h ".printf \"[Final Result] %04x\\n\", @rsi; gc"
```

3. 启动三环程序
4. 执行`maze_probe_usermode.exe bridge`

## 执行效果

输出:

```
[probe] mode=bridge, source=C:\maze_bridge\maze_leak.txt
[probe] opened event Global\MazeMoveOK
[probe] opened event Global\MazeMoveWall
[probe] opened semaphore Global\{A7F3B2C1-9E4D-4C8A-B5D6-1F2E3A4B5C6D}
[probe] opened semaphore Global\{B8E2C3D0-0F5A-5D9B-C6E7-2A3F4B5C6D7E}
[move-bridge] seq=0 dir=0x52 result=1
[move-bridge] seq=1 dir=0x53 result=1
...
[move-bridge] seq=577 dir=0x53 result=2
[move-bridge] seq=578 dir=0x53 result=2
[move-bridge] seq=579 dir=0x53 result=2
[map] 13x13
S......#.....
######.###.#.
.....#.....#.
.###.#######.
.#.........#.
.#.#.#####.#.
.#.#.#...#.#.
.#.###.#.###.
.#.....#.#...
.#######.#.##
...#...#.#.#.
##.#.#.#.#.#.
.....#.#....E
[probe] done, status=OK
```

