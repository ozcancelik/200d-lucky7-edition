# define the module name - make sure name is max 8 characters
MODULE_NAME = mlv_lite
MODULE_OBJS = $(BUILD_DIR)/mlv_lite.o \
              $(BUILD_DIR)/mlv.o \
              $(BUILD_DIR)/lossless.o
TOP_DIR = ../../..

# include modules environment
include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete

$(BUILD_DIR)/mlv.o: ../mlv_rec/mlv.c
	$(CC) $(CFLAGS) $(CDEPS_FLAGS) -c -o $@ $<

$(BUILD_DIR)/lossless.o: ../../silent/lossless.c
	$(CC) $(CFLAGS) $(CDEPS_FLAGS) -c -o $@ $<
