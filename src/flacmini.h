#ifndef FLACMINI_H
#define FLACMINI_H
/* flacmini —— 自研 FLAC 流解码器（教学实现）
 * 支持范围：16bit、单声道/立体声、任意块大小(<=4096)、
 *           CONSTANT/VERBATIM/FIXED(0-4)/LPC(1-32 阶) 子帧、
 *           分区 Rice 残差解码、left/side·right/side·mid/side 立体声去相关、
 *           SEEKTABLE 元数据定位（无表时回退到流起点）。
 * 不支持：24bit 及以上位深、>2 声道、Ogg 封装（遇到即报错退出）。
 *
 * 同文件提供 libFLAC 兼容接口（本项目音乐播放器的调用面）：
 * main_epiano.cpp 只需把 <FLAC/stream_decoder.h> 换成 <flacmini.h>
 * 即可在不改动音乐播放逻辑的情况下切换解码器实现。 */
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============ 原生 API ============ */
typedef struct flacmini flacmini_t;

/* 打开文件并解析元数据（fLaC 魔数、STREAMINFO、SEEKTABLE）。
 * 返回 0 成功（*out 持有句柄）；负数失败（文件/格式不支持）。 */
int  flacmini_open(flacmini_t **out, const char *path);
void flacmini_close(flacmini_t *f);

/* 解码一帧。返回 1 = 成功解出一帧；0 = 流结束；负数 = 解析错误。
 * 解码样本经 flacmini_channel() 访问（去相关后的最终样本）。 */
int  flacmini_process_single(flacmini_t *f);

/* 帧级访问（process_single 返回 1 后有效） */
uint32_t flacmini_frame_blocksize(flacmini_t *f);
uint32_t flacmini_frame_channels(flacmini_t *f);
const int32_t *flacmini_channel(flacmini_t *f, int ch);

/* STREAMINFO 元数据 */
uint32_t flacmini_stream_rate(flacmini_t *f);
uint32_t flacmini_stream_channels(flacmini_t *f);
uint32_t flacmini_stream_bps(flacmini_t *f);
uint64_t flacmini_total_samples(flacmini_t *f);
const uint8_t *flacmini_stream_md5(flacmini_t *f);   /* 16 字节 */

/* 绝对样本定位：优先 SEEKTABLE，无表时从流起点线性解码推进。
 * 返回 0 成功；负数失败。 */
int  flacmini_seek_absolute(flacmini_t *f, uint64_t sample);

/* ============ libFLAC 兼容接口（调用面子集） ============ */
typedef struct flacmini FLAC__StreamDecoder;
typedef int32_t FLAC__int32;

typedef enum {
    FLAC__STREAM_DECODER_SEARCH_FOR_METADATA = 0,
    FLAC__STREAM_DECODER_END_OF_STREAM       = 1
} FLAC__StreamDecoderState;

typedef enum {
    FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE = 0,
    FLAC__STREAM_DECODER_WRITE_STATUS_ABORT    = 1
} FLAC__StreamDecoderWriteStatus;

typedef enum {
    FLAC__STREAM_DECODER_INIT_STATUS_OK                  = 0,
    FLAC__STREAM_DECODER_INIT_STATUS_ERROR_OPENING_FILE  = 1,
    FLAC__STREAM_DECODER_INIT_STATUS_UNSUPPORTED_CONTAINER = 2
} FLAC__StreamDecoderInitStatus;

#define FLAC__METADATA_TYPE_STREAMINFO 0

typedef struct {
    int type;
    union {
        struct {
            uint32_t sample_rate;
            uint32_t channels;
            uint32_t bits_per_sample;
            uint64_t total_samples;
        } stream_info;
    } data;
} FLAC__StreamMetadata;

typedef struct {
    struct { uint32_t blocksize; uint32_t channels; uint32_t sample_rate; } header;
} FLAC__Frame;

typedef FLAC__StreamDecoderWriteStatus (*FLAC__StreamDecoderWriteCallback)(
    const FLAC__StreamDecoder *dec, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data);
typedef void (*FLAC__StreamDecoderMetadataCallback)(
    const FLAC__StreamDecoder *dec, const FLAC__StreamMetadata *m, void *client_data);
typedef void (*FLAC__StreamDecoderErrorCallback)(
    const FLAC__StreamDecoder *dec, int status, void *client_data);

FLAC__StreamDecoder *FLAC__stream_decoder_new(void);
void FLAC__stream_decoder_delete(FLAC__StreamDecoder *d);
static inline void FLAC__stream_decoder_set_md5_checking(FLAC__StreamDecoder *d, int v)
{ (void)d; (void)v; }   /* MD5 校验由对拍工具独立实现，播放器无需开启 */

FLAC__StreamDecoderInitStatus FLAC__stream_decoder_init_file(
    FLAC__StreamDecoder *d, const char *path,
    FLAC__StreamDecoderWriteCallback wcb, FLAC__StreamDecoderMetadataCallback mcb,
    FLAC__StreamDecoderErrorCallback ecb, void *client);

FLAC__StreamDecoderState FLAC__stream_decoder_get_state(const FLAC__StreamDecoder *d);
int FLAC__stream_decoder_process_single(FLAC__StreamDecoder *d);
int FLAC__stream_decoder_seek_absolute(FLAC__StreamDecoder *d, uint64_t sample);

#ifdef __cplusplus
}
#endif
#endif /* FLACMINI_H */
