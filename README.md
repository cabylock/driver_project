# sbpipe — Character Pipe Driver

## Thành phần
- `sbpipe.c`: driver chính (`/dev/sbpipe0`, `/dev/sbpipe1`).
- `sbpipe_bug.c`: bản cố ý nhả lock sớm trong `sbpipe_write` để kiểm chứng bộ test bắt lỗi thật.
- `Makefile`: biên dịch `sbpipe.ko` và `./test`.
- `test.c`: bộ test chức năng (`TC-01`..`TC-12`) và stress test 4W/4R (`TC-13`).
- `run_tests.sh`: script chạy toàn bộ `TC-01`..`TC-16`, kiểm tra `rmmod` và `dmesg`, trả mã `0` khi đạt tất cả.

## Biên dịch
```bash
make
```


## Nạp / gỡ module thủ công
```bash
sudo insmod sbpipe.ko              # mặc định capacity=4096 (tối thiểu 64)
sudo insmod sbpipe.ko capacity=256 
sudo rmmod sbpipe
```


## Chạy test
```bash
sudo ./run_tests.sh       # chạy toàn bộ, mặc định stress 65s
sudo ./run_tests.sh 65    


./test tc01..tc12: run 1 test
./test all : run all tests
./test all 65 : run test 65s stress
```

## Test với phiên bản lỗi  `sbpipe_bug.c`
```bash
cp sbpipe_bug.c sbpipe.c && sudo ./run_tests.sh
git checkout sbpipe.c
```

