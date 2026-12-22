# ============================================================
PROJECT_ROOT := $(CURDIR)
.DEFAULT_GOAL := all

CROSS_COMPILE := aarch64-linux-gnu-
CC  := $(CROSS_COMPILE)gcc
CXX := $(CROSS_COMPILE)g++
STRIP := $(CROSS_COMPILE)strip

SDK_ROOT ?= /home/ebaina/Workspace/HongOUPI/Hi3519DV500_SDK_V2.0.2.0_MPP_Sample

OBJ_DIR := obj
BIN_DIR := build
TARGET := dxzh_qnq

THIRD_PARTY := $(PROJECT_ROOT)/3rdparty
OPENSSL_DIR := $(THIRD_PARTY)/openssl
ZLIB_DIR    := $(THIRD_PARTY)/zlib
GSOAP_DIR   := $(THIRD_PARTY)/gsoap
FFMPEG_DIR  := $(THIRD_PARTY)/ffmpeg
RTSP_DIR    := $(THIRD_PARTY)/rtsp
CURL_DIR    := $(THIRD_PARTY)/curl
NANORADAR_DIR := $(THIRD_PARTY)/nanoradar
GSOAP_CUSTOM_DIR := $(GSOAP_DIR)/share/gsoap/custom

CPP_SRCS := main.cpp video_pipeline.cpp video_pipeline_internal.cpp video_pipeline_rtp.cpp video_pipeline_yolo.cpp message_handler.cpp file_processor.cpp ads1115_reader.cpp gpio_control.cpp network_utils.cpp \
            wifi_manager.cpp cellular_manager.cpp onvif_manager.cpp \
            photo_manager.cpp udp_comm.cpp nanoradar_sdk_probe.cpp soapC.cpp dom.cpp \
            soapClient.cpp stdsoap2.cpp audio_alarm.cpp audio_broadcast.cpp default_config.cpp \
            hls_writer.cpp flv_stream.cpp ptz_control.cpp
LOCAL_C_SRCS := wsseapi.c smdevp.c mecevp.c wsaapi.c struct_timeval.c
ACL_OBJS := sample_common_svp_npu.onvif.o sample_common_svp_npu_model.onvif.o

CPP_OBJS := $(CPP_SRCS:.cpp=.o)
LOCAL_C_OBJS := $(LOCAL_C_SRCS:.c=.o)
ACL_OBJS_PREFIXED := $(addprefix $(OBJ_DIR)/, $(ACL_OBJS))

OBJ_FILES := $(addprefix $(OBJ_DIR)/, $(CPP_OBJS) $(LOCAL_C_OBJS)) $(ACL_OBJS_PREFIXED)
DEP_FILES := $(OBJ_FILES:.o=.d)

COMMON_DEFS := -DWITH_OPENSSL -DWITH_DOM -DWITH_PTHREAD -D_REENTRANT \
               -DWITH_XSD -DWITH_FULL -DSOAP_DEBUG -DWITH_WS -DDEBUG -D_GNU_SOURCE
COMMON_DEFS += -DOT_ACODEC_TYPE_INNER

COMMON_INCS := -I$(GSOAP_DIR)/include -I$(OPENSSL_DIR)/include \
               -I$(ZLIB_DIR)/include -I$(FFMPEG_DIR)/include -I$(CURL_DIR)/include \
               -I$(NANORADAR_DIR)/include \
               -I$(SDK_ROOT)/include/3rdparty \
               -I$(SDK_ROOT)/src/svp/common -I$(SDK_ROOT)/src/common \
               -I$(SDK_ROOT)/include/hisilicon \
               -I$(SDK_ROOT)/include/hisilicon/exp_inc \
               -I$(SDK_ROOT)/include/hisilicon/module \
               -I$(SDK_ROOT)/include/vendor \
               -I$(PROJECT_ROOT)/src -I.

CXXFLAGS += $(COMMON_DEFS) $(COMMON_INCS) -std=c++11 -MMD -MP
CFLAGS   += $(COMMON_DEFS) $(COMMON_INCS) -MMD -MP

# 像素转换、叠加绘制及 NAL 解析逐帧执行；保留调试信息，
# 仅为项目自有媒体代码启用编译优化。
MEDIA_OBJS := $(addprefix $(OBJ_DIR)/,main.o video_pipeline.o video_pipeline_internal.o video_pipeline_rtp.o video_pipeline_yolo.o photo_manager.o audio_alarm.o audio_broadcast.o hls_writer.o flv_stream.o)
$(MEDIA_OBJS): CXXFLAGS += -O2 -g
$(MEDIA_OBJS): Makefile

LDFLAGS := -L$(OPENSSL_DIR)/lib -L$(ZLIB_DIR)/lib -L$(FFMPEG_DIR)/lib \
           -L$(NANORADAR_DIR)/lib -L$(SDK_ROOT)/lib/hisilicon \
           -Wl,-rpath-link,$(NANORADAR_DIR)/lib -Wl,-rpath-link,$(SDK_ROOT)/lib/hisilicon \
           -Wl,-rpath,'$$ORIGIN/lib'
RTSP_LIB := $(RTSP_DIR)/libxoprtsp.a
CURL_LIB := $(CURL_DIR)/lib/libcurl.a
NANORADAR_LIB_NAMES := libnanoradar_sdk.so libspc865_mergec.so libminizip.so.1
NANORADAR_DEPLOY_LIBS := $(addprefix $(BIN_DIR)/lib/,$(NANORADAR_LIB_NAMES))
AUDIO_LIB_NAMES := libmp3_enc.so libmp3_lame.so libsecurec.so
AUDIO_DEPLOY_LIBS := $(addprefix $(BIN_DIR)/lib/,$(AUDIO_LIB_NAMES))

LIBS := -lssl -lcrypto -lz -lavformat -lavcodec -lavutil -lswresample -lswscale
LIBS += $(CURL_LIB)
LIBS += -lnanoradar_sdk -lspc865_mergec -l:libminizip.so.1
LIBS += -lpthread -lm
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_audio.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libvoice_engine.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libupvqe.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libdnvqe.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_audio_adp.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libopus.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libaac_dec.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libaac_comm.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libaac_sbr_dec.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libmp3_dec.a
LIBS += -lmp3_enc -lmp3_lame
LIBS += $(SDK_ROOT)/lib/hisilicon/libaac_enc.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libaac_sbr_enc.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libsecurec.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_sysbind.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_sysmem.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_ive.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libsvp_acl.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libprotobuf-c.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_km.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libot_mpi_isp.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libss_mpi_isp.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libdehaze.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libextend_stats.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libdrc.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libldci.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libbnr.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libcalcflicker.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libir_auto.a
LIBS += $(SDK_ROOT)/lib/hisilicon/libacs.a
LIBS += -ldl

vpath %.cpp . src/
vpath %.c . $(GSOAP_CUSTOM_DIR)

all: $(BIN_DIR)/$(TARGET) $(BIN_DIR)/ptz_cli $(NANORADAR_DEPLOY_LIBS) $(AUDIO_DEPLOY_LIBS)

# 云台本地通道的 CGI 客户端：板上 BusyBox nc 通常不支持 -U（Unix domain socket），
# 因此单独构建该小工具，由 scripts/ptz.sh 调用，不链接进主程序。
$(BIN_DIR)/ptz_cli: $(OBJ_DIR)/ptz_cli.o | $(OBJ_DIR) $(BIN_DIR)
	$(CXX) -o $@ $< -lpthread

$(BIN_DIR):
	@mkdir -p $(BIN_DIR)

$(BIN_DIR)/$(TARGET): $(OBJ_FILES) | $(NANORADAR_DEPLOY_LIBS) $(AUDIO_DEPLOY_LIBS)
	@mkdir -p $(BIN_DIR)
	$(CXX) -o $@ $^ $(RTSP_LIB) $(LDFLAGS) -Wl,--start-group $(LIBS) -Wl,--end-group

$(BIN_DIR)/lib/%: $(NANORADAR_DIR)/lib/%
	@mkdir -p $(BIN_DIR)/lib
	cp -f $< $@

$(BIN_DIR)/lib/libmp3_enc.so: $(SDK_ROOT)/lib/hisilicon/libmp3_enc.so
	@mkdir -p $(BIN_DIR)/lib
	cp -f $< $@

$(BIN_DIR)/lib/libmp3_lame.so: $(SDK_ROOT)/lib/hisilicon/libmp3_lame.so
	@mkdir -p $(BIN_DIR)/lib
	cp -f $< $@

$(BIN_DIR)/lib/libsecurec.so: $(SDK_ROOT)/lib/hisilicon/libsecurec.so
	@mkdir -p $(BIN_DIR)/lib
	cp -f $< $@

$(OBJ_FILES): | $(OBJ_DIR)

$(OBJ_DIR):
	@mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/%.o: %.cpp
	@$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: %.c
	@$(CXX) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/sample_common_svp_npu.onvif.o: $(SDK_ROOT)/src/svp/common/sample_common_svp_npu.c
	@$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/sample_common_svp_npu_model.onvif.o: $(SDK_ROOT)/src/svp/common/sample_common_svp_npu_model.c
	@$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/main.o: CXXFLAGS += -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers

-include $(DEP_FILES)

clean:
	@rm -rf $(OBJ_DIR) $(BIN_DIR)

.PHONY: all clean
