CC = gcc
CFLAGS = -Wall -Wextra -pthread
SRC = v1_capture/multi_camera.c v1_capture/image_proc.c

all: multi

# 假帧模式：本机验证整条数据流，不依赖硬件
multi: $(SRC)
	$(CC) $(CFLAGS) $(SRC) -o multi -ljpeg

# 真帧模式：板子上接 UVC 摄像头采集
multi_real: $(SRC)
	$(CC) $(CFLAGS) -DFAKE_CAPTURE=0 $(SRC) -o multi_real -ljpeg

clean:
	rm -f multi multi_real *.jpg

.PHONY: all clean multi multi_real
