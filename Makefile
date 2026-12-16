KDIR ?= /lib/modules/$(shell uname -r)/build
obj-m += sbpipe.o
ccflags-y := -Wall -Werror

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
	gcc -O2 -Wall -Wextra -Werror -pthread test.c -o test

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f test
