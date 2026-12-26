@echo off
if exist s3d.log del s3d.log

echo === 1/7: Auto-detect ===
descentr.exe

echo === 2/7: 512x384 ===
descentr.exe -s3d-res=512x384

echo === 3/7: 640x480 Double Buffer ===
descentr.exe -s3d-res=640x480 -s3d-notriple

echo === 4/7: 640x480 Triple Buffer ===
descentr.exe -s3d-res=640x480 -s3d-triple

echo === 5/7: 800x600 ===
descentr.exe -s3d-res=800x600

echo === 6/7: Nearest Filter ===
descentr.exe -s3d-nofilter

echo === 7/7: 800x600 Triple + Nearest ===
descentr.exe -s3d-res=800x600 -s3d-triple -s3d-nofilter

echo.
echo === S3D.LOG SUMMARY ===
if exist s3d.log type s3d.log
if not exist s3d.log echo s3d.log was not created.
pause
