@echo off
rem Removes the X-USB Simulator ASIO driver registration (asks for admin).
powershell -NoProfile -Command "Start-Process regsvr32 -ArgumentList '/u','\"%~dp0x_usb_sim_asio.dll\"' -Verb RunAs -Wait"
echo Driver unregistered.
pause
