/**
 * @file    storage_service.c
 * @brief   参数存盘服务实现（syscfg 单条记录 + 三字段校验 + 延时防抖）
 * @depend  system/includes.h、syscfg_id.h、storage_service.h、user_config.h
 */

#include <string.h>

#include "system/includes.h"
#include "syscfg_id.h"

#include "storage_service.h"
#include "user_config.h"

/* ============================ 1. 常量 ============================ */

/** 记录头魔数：区分"本模块写过"和"空白/被踩过的 flash" */
#define STORAGE_SERVICE_MAGIC 0xC5u
/** 布局版本：字段语义变化（不是长度变化）时必须加 1 */
#define STORAGE_SERVICE_VERSION 1u
/** 头长度：magic + version + payload 字节数 */
#define STORAGE_SERVICE_HEADER_BYTES 3u
/** 一条记录的最大长度 */
#define STORAGE_SERVICE_RECORD_MAX                                             \
    (STORAGE_SERVICE_HEADER_BYTES + STORAGE_SERVICE_PAYLOAD_MAX)

/** 倒计时初值（单位 10ms） */
#define STORAGE_SERVICE_COUNT_DOWN_TICKS (LED_STORAGE_DELAY_SAVE_MS / 10u)

/* ============================ 2. 状态 ============================ */

/** 读写的整条记录缓冲（含头） */
static uint8_t storage_service_record[STORAGE_SERVICE_RECORD_MAX];
/** 调用方绑定的参数区 */
static void *storage_service_payload;
/** 参数区字节数 */
static uint16_t storage_service_payload_bytes;
/** 倒计时剩余拍数 */
static uint16_t storage_service_count_down;
/** 是否有待落盘的改动 */
static uint8_t storage_service_is_dirty;

/* ============================ 3. 实现 ============================ */

int storage_service_init(void *payload, uint16_t payload_bytes)
{
    if ((payload == 0) || (payload_bytes == 0u) ||
        (payload_bytes > STORAGE_SERVICE_PAYLOAD_MAX)) {
        return LED_ERR_PARAM;
    }

    storage_service_payload = payload;
    storage_service_payload_bytes = payload_bytes;
    storage_service_count_down = 0u;
    storage_service_is_dirty = 0u;

    memset(storage_service_record, 0, sizeof(storage_service_record));
    return LED_OK;
}

uint8_t storage_service_load(void)
{
    uint16_t total_bytes;
    int read_bytes;

    if (storage_service_payload == 0) {
        return 1u;
    }

    total_bytes =
        (uint16_t)(STORAGE_SERVICE_HEADER_BYTES + storage_service_payload_bytes);
    memset(storage_service_record, 0, sizeof(storage_service_record));

    /* 读不满（没写过 / 写短了）时缓冲已清零，头必然不匹配，统一走默认值分支 */
    read_bytes = syscfg_read((uint16_t)LED_STORAGE_CFG_ID, storage_service_record,
                             total_bytes);
    if (read_bytes != (int)total_bytes) {
        return 1u;
    }
    if (storage_service_record[0] != STORAGE_SERVICE_MAGIC) {
        return 1u;
    }
    if (storage_service_record[1] != STORAGE_SERVICE_VERSION) {
        return 1u;
    }
    if (storage_service_record[2] != (uint8_t)storage_service_payload_bytes) {
        return 1u;
    }

    memcpy(storage_service_payload, &storage_service_record[STORAGE_SERVICE_HEADER_BYTES],
           storage_service_payload_bytes);
    return 0u;
}

void storage_service_mark_dirty(void)
{
    if (storage_service_payload == 0) {
        return;
    }
    storage_service_is_dirty = 1u;
    storage_service_count_down = STORAGE_SERVICE_COUNT_DOWN_TICKS;
}

uint8_t storage_service_tick_10ms(void)
{
    if (storage_service_is_dirty == 0u) {
        return 0u;
    }
    if (storage_service_count_down > 0u) {
        storage_service_count_down--;
    }
    /* 先清标志再返回，保证"到点"只上报一次 */
    if (storage_service_count_down == 0u) {
        storage_service_is_dirty = 0u;
        return 1u;
    }
    return 0u;
}

int storage_service_write_now(void)
{
    uint16_t total_bytes;
    int write_bytes;

    if (storage_service_payload == 0) {
        return LED_ERR_NOT_READY;
    }

    total_bytes =
        (uint16_t)(STORAGE_SERVICE_HEADER_BYTES + storage_service_payload_bytes);

    storage_service_record[0] = STORAGE_SERVICE_MAGIC;
    storage_service_record[1] = STORAGE_SERVICE_VERSION;
    storage_service_record[2] = (uint8_t)storage_service_payload_bytes;
    memcpy(&storage_service_record[STORAGE_SERVICE_HEADER_BYTES],
           storage_service_payload, storage_service_payload_bytes);

    write_bytes = syscfg_write((uint16_t)LED_STORAGE_CFG_ID, storage_service_record,
                               total_bytes);

    storage_service_is_dirty = 0u;
    storage_service_count_down = 0u;

    return (write_bytes == (int)total_bytes) ? LED_OK : LED_ERR_STATE;
}
