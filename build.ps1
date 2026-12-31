# 用本机 WinLibs g++ 编译原型（静态链接，不依赖额外 DLL）
param([switch]$ProfileGuided)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
New-Item -ItemType Directory -Force "$root\bin" | Out-Null
# x86-64-v2（2009 年以后的 CPU）：要发给别人用，不能用 -march=native
$flags = @('-std=c++20', '-O3', '-march=x86-64-v2', '-mtune=generic', '-municode', '-static', '-pthread', '-Wall', '-Wno-sign-compare')
# kmdec 的检查更新（src\update.h）和峰值内存记录要用 WinHTTP、ShellExecute 和 PSAPI
$libs = @('-lwinhttp', '-lshell32', '-lpsapi')
foreach ($t in 'meshgen', 'meshdiff', 'meshshot') {
    & g++ @flags "$root\src\$t.cpp" -o "$root\bin\$t.exe" @libs
    if ($LASTEXITCODE -ne 0) { throw "编译 $t 失败" }
}
# 两个入口链接同一个目标文件，保证命令行跑分和插件使用同一份优化后的减面代码。
Push-Location -LiteralPath $root
try {
    $mode = @()
    $obj = 'bin/kmdec.o'
    if ($ProfileGuided) {
        # 每次隔离计数器，避免旧版编译或并发任务留下的样本污染本次训练。
        $dir = 'bin/profile-' + [guid]::NewGuid().ToString('N')
        New-Item -ItemType Directory $dir | Out-Null
        $obj = "$dir/kmdec.o"
        & g++ @flags -fprofile-generate -fprofile-update=atomic -c src/kmdec.cpp -o $obj
        if ($LASTEXITCODE) { throw '编译插桩版本失败' }
        & g++ @flags -fprofile-generate $obj -o "$dir/train.exe" @libs
        if ($LASTEXITCODE) { throw '链接插桩版本失败' }
        & python tools/train_worker.py $dir
        if ($LASTEXITCODE -or !(Test-Path -LiteralPath "$dir/kmdec.gcda")) { throw '未生成优化样本' }
        $mode = @('-fprofile-use','-fprofile-correction','-fprofile-partial-training','-Werror=missing-profile')
    }
    & g++ @flags @mode -c src/kmdec.cpp -o $obj
    if ($LASTEXITCODE) { throw '编译减面核心失败' }
    & g++ @flags $obj -o bin/kmdec.exe @libs
    if ($LASTEXITCODE) { throw '链接 kmdec 失败' }
    & g++ @flags -mwindows $obj -o bin/KMDecimate.exe @libs
    if ($LASTEXITCODE) { throw '链接 KMDecimate 失败' }
} finally {
    Pop-Location
}
"编译完成：$root\bin"
