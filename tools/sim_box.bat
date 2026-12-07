@echo off
chcp 65001 >nul
echo ============================================
echo  物流节点逻辑自检（不接板子）
echo  需要：网关板已上电、电脑与网关同一热点
echo ============================================
echo.
set /p GW=请输入网关板串口打印的 IP：
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0sim_box.ps1" -Gw "%GW%"
pause
