# pl_mm2s.ko 빌드 (보드에서 make). 소스는 zcu104_pl_mm2s_kernel_requirements.md 3.3~3.5 그대로이며,
# test_mm2s 예제는 Aurora TX 프레임 길이(1,843,200 B)와 맞지 않아 빼고 모듈만 빌드한다.
# 레시피 줄은 반드시 탭으로 시작해야 한다.
obj-m := pl_mm2s.o

KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: all module clean

all: module

module:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
