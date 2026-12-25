/* STM32N657 VENC, frame mode. Keep CPU-only allocations on the newlib heap. */
#include "apollo_h264.h"
#include "main.h"
#include "stm32n6xx_ll_venc.h"
#include "h264encapi.h"
#include "ewl.h"
#include <string.h>

#include "avc_hd.h"
enum { W = 640, H = 560, QP = 24, POOL_KB = 840 };
_Static_assert(W * H * 3 / 2 <= 704 * 832, "NV12 exceeds snapshot buffer");
_Static_assert((W * H * 3 / 2) % 32 == 0, "cache line alignment");
enum { GOP = 10, AVC_PREFIX = 512, OUTPUT = 56 * 1024 };
static struct {
    uint8_t pool[POOL_KB * 1024];
    uint8_t stream[AVC_PREFIX + OUTPUT];
} shared __attribute__((aligned(32)));
static uint32_t used;
static H264EncInst encoder;
static H264EncIn input;
static uint32_t header_size;
static unsigned since_idr;

/* ST's weak linear allocator normally uses cacheable malloc. VENC and CPU
 * share this arena instead. All allocations live until reset, no per-frame
 * allocation or reinitialisation. */
i32 EWLMallocLinear(const void *instance, u32 size, EWLLinearMem_t *mem)
{
    if (!instance || !mem || !size || size > sizeof(shared.pool) - used) return EWL_ERROR;
    mem->virtualAddress = (u32 *)(void *)(shared.pool + used);
    mem->busAddress = (ptr_t)mem->virtualAddress;
    mem->size = size;
    used += (size + 31U) & ~31U;
    return EWL_OK;
}

void EWLFreeLinear(const void *instance, EWLLinearMem_t *mem)
{
    (void)instance;
    if (mem) memset(mem, 0, sizeof(*mem));
}

int apollo_h264_init(void)
{
    /* Apollo runs privileged with no application MPU regions. Do not
     * overwrite an active MPU policy if a different loader supplied one. */
    if (MPU->CTRL & MPU_CTRL_ENABLE_Msk) return -1;
    const uint32_t base = (uint32_t)&shared;
    SCB_CleanInvalidateDCache_by_Addr((void *)&shared, sizeof(shared));
    ARM_MPU_SetMemAttr(0, ARM_MPU_ATTR(ARM_MPU_ATTR_NON_CACHEABLE, ARM_MPU_ATTR_NON_CACHEABLE));
    ARM_MPU_SetRegion(0, ARM_MPU_RBAR(base, ARM_MPU_SH_NON, 0, 0, 1),
                      ARM_MPU_RLAR(base + sizeof(shared) - 1U, 0));
    ARM_MPU_Enable(MPU_CTRL_PRIVDEFENA_Msk);

    RIMC_MasterConfig_t master = {.MasterCID = RIF_CID_1,
                                   .SecPriv = RIF_ATTRIBUTE_SEC | RIF_ATTRIBUTE_PRIV};
    HAL_RIF_RIMC_ConfigMasterAttributes(RIF_MASTER_INDEX_VENC, &master);
    HAL_RIF_RISC_SetSlaveSecureAttributes(RIF_RISC_PERIPH_INDEX_VENC,
                                          RIF_ATTRIBUTE_SEC | RIF_ATTRIBUTE_PRIV);
    __HAL_RCC_SYSCFG_CLK_ENABLE();
    HAL_SYSCFG_EnableVENCRAMReserved();
    if (LL_VENC_IS_VENCRAM_SYSTEM_ACCESSIBLE()) return -2;
    LL_VENC_Init();
    H264EncConfig config = {
        .streamType = H264ENC_BYTE_STREAM,
        .viewMode = H264ENC_BASE_VIEW_SINGLE_BUFFER,
        .width = W, .height = H, .level = H264ENC_LEVEL_3,
        .frameRateNum = 20, .frameRateDenom = 1, .refFrameAmount = 1
    };
    if (H264EncInit(&config, &encoder) != H264ENC_OK) return -3;
    H264EncPreProcessingCfg pre = {0};
    if (H264EncGetPreProcessing(encoder, &pre) != H264ENC_OK) return -4;
    pre.inputType = H264ENC_YUV420_SEMIPLANAR;
    pre.origWidth = W;
    pre.origHeight = H;
    if (H264EncSetPreProcessing(encoder, &pre) != H264ENC_OK) return -5;
    H264EncRateCtrl rate = {0};
    if (H264EncGetRateCtrl(encoder, &rate) != H264ENC_OK) return -6;
    rate.pictureSkip = rate.pictureRc = rate.mbRc = rate.hrd = 0;
    rate.gopLen = GOP;
    rate.qpHdr = QP;
    rate.intraQpDelta = 0;
    rate.longTermPicRate = 0;
    if (H264EncSetRateCtrl(encoder, &rate) != H264ENC_OK) return -7;
    input.pOutBuf = (u32 *)(void *)(shared.stream + AVC_PREFIX);
    input.busOutBuf = (ptr_t)input.pOutBuf;
    input.outBufSize = OUTPUT;
    input.ipf = H264ENC_REFERENCE_AND_REFRESH;
    H264EncOut out = {0};
    if (H264EncStrmStart(encoder, &input, &out) != H264ENC_OK ||
        !out.streamSize || out.streamSize > AVC_PREFIX) return -8;
    header_size = out.streamSize;
    memcpy(shared.stream + AVC_PREFIX - header_size, input.pOutBuf, header_size);
    return 0;
}

void apollo_h264_request_idr(void) { since_idr = 0; }

int apollo_h264_encode(uint8_t image[704][832], const uint8_t **access_unit)
{
    /* Snapshot DMA has stopped. Finish all CPU writes and evict dirty lines
     * before VENC reads this buffer and before the next capture reuses it. */
    uint8_t *nv12 = (uint8_t *)(void *)image;
    avc_hd_nv12(nv12);
    SCB_CleanInvalidateDCache_by_Addr((void *)nv12, W * H * 3 / 2);
    input.busLuma = (ptr_t)nv12;
    input.busChromaU = input.busChromaV = (ptr_t)(nv12 + W * H);
    __DSB();
    input.codingType = since_idr ? H264ENC_PREDICTED_FRAME : H264ENC_INTRA_FRAME;
    H264EncOut out = {0};
    H264EncRet rc = H264EncStrmEncode(encoder, &input, &out, NULL, NULL, NULL);
    if (rc != H264ENC_FRAME_READY || !out.streamSize || out.streamSize > OUTPUT ||
        (!since_idr && out.codingType != H264ENC_INTRA_FRAME)) return -9;
    input.timeIncrement = 1;
    unsigned prefix = out.codingType == H264ENC_INTRA_FRAME ? header_size : 0U;
    *access_unit = shared.stream + AVC_PREFIX - prefix;
    since_idr = (since_idr + 1U) % GOP;
    return (int)(out.streamSize + prefix);
}
