/* ========================================================================
 * Ollama 图片理解测试程序
 *
 * 使用 CM_PART_IMAGE_DATA（内联二进制）向本地 ollama qwen4 模型
 * 发送图片，验证多模态图片理解功能。
 *
 * 前提：本地 ollama 运行在 http://localhost:11434
 *       已拉取 qwen4:latest（capabilities 包含 vision）
 * ======================================================================== */

#include <cmodel/cmodel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cm_status_t noop_credential_provider(void *userdata,
                                            cm_str_view_t endpoint_id,
                                            char *out_buf, size_t buf_cap,
                                            size_t *out_len) {
    (void)userdata; (void)endpoint_id; (void)out_buf; (void)buf_cap; (void)out_len;
    return CM_OK;
}

/* 读取整个文件到内存，返回 malloc 分配的 buffer（需 caller free） */
static unsigned char *read_file(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    unsigned char *buf = (unsigned char *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) { free(buf); return NULL; }
    *out_size = (size_t)sz;
    return buf;
}

int main(void) {
    const char *image_path = "/tmp/test_image.png";

    size_t img_size = 0;
    unsigned char *img_data = read_file(image_path, &img_size);
    if (!img_data) {
        fprintf(stderr, "无法读取图片文件: %s\n", image_path);
        return EXIT_FAILURE;
    }

    printf("图片文件: %s (%zu 字节)\n", image_path, img_size);

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_client_t *client = cm_client_create(NULL, &err);
    if (!client) {
        fprintf(stderr, "client_create 失败\n");
        free(img_data);
        return EXIT_FAILURE;
    }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ollama-vision");
    ep.protocol = CM_PROTOCOL_OLLAMA;
    ep.base_url = CM_STR_LIT("http://localhost:11434");
    ep.credential_provider = noop_credential_provider;
    ep.request_timeout_ms = 600000;  /* qwen4 56B 多模态推理较慢 */

    cm_model_config_t model;
    cm_model_config_init(&model);
    model.id = CM_STR_LIT("vision");
    model.endpoint_id = CM_STR_LIT("ollama-vision");
    model.remote_model = CM_STR_LIT("qwen4");
    model.capabilities.known  = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_VISION;
    model.capabilities.supported = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_VISION;

    if (cm_client_add_endpoint(client, &ep, &err) != CM_OK ||
        cm_client_add_model(client, &model, &err) != CM_OK ||
        cm_client_start(client, &err) != CM_OK) {
        fprintf(stderr, "client 设置失败: %s (%.*s)\n",
                cm_status_str(err.code),
                (int)err.message.len, err.message.data ? err.message.data : "");
        free(img_data);
        cm_client_destroy(client);
        return EXIT_FAILURE;
    }
    printf("client 启动成功，模型: qwen4 (CM_CAP_VISION 已声明)\n");

    /* 构建消息：文本 + 图片二进制数据 */
    cm_content_part_t parts[2];

    cm_content_part_init(&parts[0], CM_PART_TEXT);
    parts[0].as.text = CM_STR_LIT("这张图片里显示了什么内容？请用中文简要回答。");

    cm_content_part_init(&parts[1], CM_PART_IMAGE_DATA);
    parts[1].as.media_data.mime_type = CM_STR_LIT("image/png");
    parts[1].as.media_data.bytes.data = (const char *)img_data;
    parts[1].as.media_data.bytes.len = img_size;

    cm_message_t msg;
    cm_message_init(&msg, CM_ROLE_USER);
    msg.parts = parts;
    msg.part_count = 2;

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("vision");
    req.messages = &msg;
    req.message_count = 1;

    printf("\n发送图片理解请求...\n");
    cm_chat_response_t *resp = NULL;
    cm_status_t rc = cm_chat(client, &req, NULL, &resp, &err);
    if (rc == CM_OK && resp) {
        const cm_message_t *reply = cm_chat_response_get_message(resp);
        if (reply) {
            for (size_t i = 0; i < reply->part_count; i++) {
                if (reply->parts[i].type == CM_PART_TEXT) {
                    printf("\n模型回答: %.*s\n",
                           (int)reply->parts[i].as.text.len,
                           reply->parts[i].as.text.data);
                }
            }
        }
        const cm_usage_t *u = cm_chat_response_get_usage(resp);
        if (u && u->available) {
            printf("Token: in=%llu out=%llu total=%llu\n",
                   (unsigned long long)u->input_tokens,
                   (unsigned long long)u->output_tokens,
                   (unsigned long long)u->total_tokens);
        }
        cm_chat_response_destroy(resp);
        printf("\n图片理解测试: 成功 ✓\n");
    } else {
        fprintf(stderr, "\n图片理解请求失败: %s (%.*s)\n",
                cm_status_str(rc),
                (int)err.message.len, err.message.data ? err.message.data : "");
        cm_error_cleanup(&err);
        free(img_data);
        cm_client_destroy(client);
        return EXIT_FAILURE;
    }

    free(img_data);
    cm_error_cleanup(&err);
    cm_client_destroy(client);
    return EXIT_SUCCESS;
}
