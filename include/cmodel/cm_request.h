/**
 * @file cm_request.h
 * @brief Chat request parameters, generation options, finish reasons, and usage.
 *
 * Defines `cm_generation_options_t` (using explicit `has_*` flags to distinguish
 * unset parameters from explicit zero values), `cm_chat_request_t`,
 * `cm_finish_reason_t`, and `cm_usage_t`.
 *
 * @note All views and pointer arrays inside `cm_chat_request_t` and
 *       `cm_generation_options_t` are non-owning. Keep them valid for
 *       synchronous calls (`cm_chat`, `cm_chat_stream`); async calls deep-copy
 *       the request graph on submission.
 * @warning Never pass credentials or API keys inside `provider_options_json`.
 * @note Strictly compatible with ISO C11 and C++11 (`extern "C"`).
 */

#ifndef CM_REQUEST_H
#define CM_REQUEST_H

#include "cm_types.h"
#include "cm_message.h"
#include "cm_tools.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Generation options: has_xxx + value separates "unset" from "explicit 0"
 * ======================================================================== */

/**
 * @brief Sampling and generation hyperparameters for chat completion.
 *
 * Each numeric option uses a paired `has_*` boolean so `0` (such as
 * `temperature = 0.0` or `seed = 0`) is only serialized when explicitly enabled.
 *
 * @note Initialize with `cm_generation_options_init()` to populate
 *       `struct_size` and leave all `has_*` flags `false`.
 */
typedef struct {
    uint32_t struct_size;                 /**< ABI size guard; set to `sizeof(cm_generation_options_t)` by `cm_generation_options_init()`. */

    bool has_temperature;                 /**< Set `true` to send `temperature` to the provider. */
    double temperature;                   /**< Sampling temperature (typically `0.0` to `2.0`). */

    bool has_top_p;                       /**< Set `true` to send `top_p` to the provider. */
    double top_p;                         /**< Nucleus sampling probability mass (`0.0` to `1.0`). */

    bool has_max_output_tokens;           /**< Set `true` to override the model's default max output tokens. */
    int64_t max_output_tokens;            /**< Maximum tokens to generate in the response. */

    bool has_frequency_penalty;           /**< Set `true` to send `frequency_penalty`. */
    double frequency_penalty;             /**< Token-frequency repetition penalty. */

    bool has_presence_penalty;            /**< Set `true` to send `presence_penalty`. */
    double presence_penalty;              /**< Token-presence topic-novelty penalty. */

    bool has_seed;                        /**< Set `true` to send deterministic sampling `seed`. */
    uint64_t seed;                        /**< Best-effort deterministic PRNG seed. */

    const cm_str_view_t *stop_sequences;  /**< Borrowed array of `stop_sequence_count` stop strings. */
    size_t stop_sequence_count;           /**< Number of entries in `stop_sequences`. */
} cm_generation_options_t;

/**
 * @brief Initializes a `cm_generation_options_t` with all options unset.
 *
 * Zeroes the struct (leaving all `has_*` booleans `false`) and sets
 * `struct_size` to `sizeof(cm_generation_options_t)`.
 *
 * @param opts Generation options structure to initialize; safe no-op if `NULL`.
 */
CM_API void cm_generation_options_init(cm_generation_options_t *opts);

/* ========================================================================
 * Chat Request
 * ======================================================================== */

/**
 * @brief Unified chat completion request passed to `cm_chat()` and
 *        `cm_chat_stream()` (and their `*_async` counterparts).
 *
 * @note Initialize with `cm_chat_request_init()` before populating fields.
 * @note All arrays (`messages`, `tools`, `options.stop_sequences`) and string
 *       views are borrowed for the duration of synchronous calls, and deep-copied
 *       by async submission functions.
 * @warning Do NOT place secrets or API keys in `provider_options_json`; use
 *          `cm_endpoint_config_t.credential_provider` instead.
 */
typedef struct {
    uint32_t struct_size;                /**< ABI size guard; set to `sizeof(cm_chat_request_t)` by `cm_chat_request_init()`. */
    cm_str_view_t model_id;              /**< SDK model identifier previously registered via `cm_client_add_model()`. */
    const cm_message_t *messages;        /**< Borrowed array of `message_count` conversation messages. */
    size_t message_count;                /**< Number of entries in `messages`. */
    const cm_tool_t *tools;              /**< Optional borrowed array of `tool_count` tool declarations. */
    size_t tool_count;                   /**< Number of entries in `tools`. */
    cm_tool_choice_t tool_choice;        /**< Tool selection policy (defaults to `CM_TOOL_CHOICE_AUTO`). */
    cm_generation_options_t options;     /**< Generation/sampling parameters. */
    cm_str_view_t response_format_json;  /**< Optional raw JSON string configuring structured/JSON output mode. */
    cm_str_view_t provider_options_json; /**< Optional namespaced provider-specific options JSON (must not contain credentials). */
} cm_chat_request_t;

/**
 * @brief Initializes a `cm_chat_request_t` with safe defaults.
 *
 * Zeroes the struct (setting `tool_choice.type` to `CM_TOOL_CHOICE_AUTO`) and
 * sets `struct_size` to `sizeof(cm_chat_request_t)`.
 *
 * @param req Chat request structure to initialize; safe no-op if `NULL`.
 */
CM_API void cm_chat_request_init(cm_chat_request_t *req);

/* ========================================================================
 * Finish Reason
 * ======================================================================== */

/**
 * @brief Normalized reason a model stopped generating tokens.
 */
typedef enum {
    CM_FINISH_STOP,           /**< Natural end-of-turn or matched stop sequence. */
    CM_FINISH_LENGTH,         /**< Reached `max_output_tokens` or context window limit. */
    CM_FINISH_TOOL_CALL,      /**< Stopped to emit one or more tool calls. */
    CM_FINISH_CONTENT_FILTER, /**< Halted by provider safety or content filtering. */
    CM_FINISH_ERROR,          /**< Terminated due to a provider-side error. */
    CM_FINISH_UNKNOWN         /**< Finish reason not reported or unrecognized. */
} cm_finish_reason_t;

/* ========================================================================
 * Usage
 * ======================================================================== */

/**
 * @brief Token consumption metrics reported by a provider.
 */
typedef struct {
    uint64_t input_tokens;     /**< Prompt/input tokens billed or processed. */
    uint64_t output_tokens;    /**< Generated completion tokens. */
    uint64_t total_tokens;     /**< Combined total tokens reported (or summed) by the provider. */
    uint64_t reasoning_tokens; /**< Subset of output tokens spent on internal reasoning/thinking, if reported. */
    uint64_t cached_tokens;    /**< Input tokens served from prompt cache, if reported. */
    uint64_t image_tokens;     /**< Image/media input tokens processed, if reported by the provider. */
    uint64_t audio_tokens;     /**< Audio input tokens processed, if reported by the provider. */
    uint64_t video_tokens;     /**< Video input tokens processed, if reported by the provider. */
    bool available;            /**< `true` if usage metrics were populated by the provider; `false` otherwise. */
} cm_usage_t;

#ifdef __cplusplus
}
#endif

#endif /* CM_REQUEST_H */
