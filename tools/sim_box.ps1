param([string]$Gw = "", [int]$Port = 8888)

# 物流节点逻辑自检：不接板子，直接用 UDP 报文模拟"基准点 -> 移开 30 米 -> 回位"
# 用法：  .\sim_box.ps1 -Gw 192.168.43.139
#     或  双击 sim_box.bat 后按提示输入网关 IP

if ([string]::IsNullOrWhiteSpace($Gw)) {
    $Gw = Read-Host "请输入网关板串口里打印的 IP（形如 192.168.43.139）"
}

Write-Host ""
Write-Host "目标网关：$Gw : $Port" -ForegroundColor Cyan
Write-Host "预期：网关串口先打印“物资基准点已记录”，再打印“偏离 30 米”，最后打印“告警解除”" -ForegroundColor DarkGray
Write-Host ""

function Send-Line([string]$msg) {
    $udp = New-Object System.Net.Sockets.UdpClient
    $bytes = [System.Text.Encoding]::ASCII.GetBytes($msg + "`n")
    [void]$udp.Send($bytes, $bytes.Length, $Gw, $Port)
    $udp.Close()
    Write-Host ("[TX {0}] {1}" -f (Get-Date -Format "HH:mm:ss"), $msg)
}

$lat = 31123456      # 31.123456 度，单位 1e-6 度
$lon = 121654321     # 121.654321 度

Write-Host "=== 第 1 步：建立基准点（应看到“物资基准点已记录”） ===" -ForegroundColor Yellow
Send-Line "NODE=BOX,GPS=1,FIX=1,LAT_E6=$lat,LON_E6=$lon,BUZ=0"
Start-Sleep -Seconds 3

Write-Host ""
Write-Host "=== 第 2 步：向北移动约 30 米（应看到“偏离 30 米”并下发蜂鸣） ===" -ForegroundColor Yellow
$lat2 = $lat + 270      # 1e-6 度纬度 ≈ 0.111 米，270 约等于 30 米
Send-Line "NODE=BOX,GPS=1,FIX=1,LAT_E6=$lat2,LON_E6=$lon,BUZ=0"
Start-Sleep -Seconds 3

Write-Host ""
Write-Host "=== 第 3 步：回到基准点（应看到“告警解除”） ===" -ForegroundColor Yellow
Send-Line "NODE=BOX,GPS=1,FIX=1,LAT_E6=$lat,LON_E6=$lon,BUZ=0"

Write-Host ""
Write-Host "已发完三条。等 12 秒后看网关串口与看板。" -ForegroundColor Green
for ($i = 12; $i -gt 0; $i--) {
    Write-Host ("  倒计时 {0} 秒" -f $i)
    Start-Sleep -Seconds 1
}
Write-Host ""
Write-Host "自检结束。若网关三条打印齐全，说明物流节点的规则链路（FR-11 / R4）实现正确。" -ForegroundColor Green
