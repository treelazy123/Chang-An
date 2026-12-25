# Only the opt-in VD55G1 video build pulls in the ST VENC sources.
ifneq (,$(filter -DAPOLLO_H264=1,$(APOLLO_SENSOR_FLAG)))
VENC_ROOT := ../../Middlewares/VideoEncoder
VENC_SRC := $(wildcard $(VENC_ROOT)/source/common/*.c $(VENC_ROOT)/source/h264/*.c $(VENC_ROOT)/port/*.c) ../../Components/spi_link/Src/apollo_h264.c
VENC_SRC := $(filter-out %/H264TestId.c %/encInputLineBuffer.c,$(VENC_SRC))
VENC_OBJ := $(addprefix ./apollo-venc/,$(notdir $(VENC_SRC:.c=.o)))
VENC_FLAGS := -I$(VENC_ROOT)/inc -I$(VENC_ROOT)/port -I$(VENC_ROOT)/source/common -I$(VENC_ROOT)/source/h264 -O2
vpath %.c $(sort $(dir $(VENC_SRC)))
./apollo-venc/%.o: %.c ../../Components/spi_link/h264.mk
	@mkdir -p $(@D)
	$(CC_TEMPLATE) $(VENC_FLAGS)
USER_OBJS += $(VENC_OBJ)
$(EXECUTABLES): $(VENC_OBJ)
-include $(VENC_OBJ:.o=.d)
endif
clean: venc-clean
venc-clean:
	-$(RM) ./apollo-venc/*.o ./apollo-venc/*.d ./apollo-venc/*.su ./apollo-venc/*.cyclo
.PHONY: venc-clean
