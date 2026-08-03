@echo off
rem Registers the X-USB Simulator ASIO driver from this folder (asks for admin).
rem NOTE: prefer the full installer - it puts the driver in Program Files where
rem unprivileged programs cannot replace it.
powershell -NoProfile -Command "Start-Process regsvr32 -ArgumentList '\"%~dp0x_usb_sim_asio.dll\"' -Verb RunAs -Wait"
echo Done. Select "X-USB Simulator" as the ASIO device in your DAW.
pause
