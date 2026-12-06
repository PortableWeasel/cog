#define _POSIX_C_SOURCE 200809L
#include "settings_v1.h"

#include "config_prefix.h"
#include "yyjson.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MODEL_FIELDS(parent, required) \
    {parent, SET_OBJECT, false, NULL}, \
    {parent ".input-modalities", SET_ARRAY, false, NULL}, \
    {parent ".output-modalities", SET_ARRAY, false, NULL}, \
    {parent ".service-id", SET_TEXT, required, NULL}, \
    {parent ".context-window-tokens", SET_UINT, false, NULL}, \
    {parent ".max-output-tokens", SET_UINT, false, NULL}, \
    {parent ".tool-calls", SET_TEXT, false, NULL},
#define LIMIT_FIELDS(name, member, bytes, zero, ceiling) \
    {"profiles.*.limits." name, SET_UINT, false, NULL}, \
    {"defaults.limits." name, SET_UINT, false, NULL},
static const struct settings_field schema[] = {
    {"schema-version", SET_UINT, true, NULL},
    {"models", SET_OBJECT, false, NULL},
    MODEL_FIELDS("models.*", true)
    {"providers", SET_OBJECT, false, NULL},
    {"providers.*", SET_OBJECT, false, NULL},
    {"providers.*.protocol", SET_TEXT, true, NULL},
    {"providers.*.base-url", SET_TEXT, true, NULL},
    {"providers.*.credential-ref", SET_TEXT, false, NULL},
    {"providers.*.ca-bundle", SET_TEXT, false, NULL},
    {"providers.*.models", SET_OBJECT, false, NULL},
    MODEL_FIELDS("providers.*.models.*", false)
    {"profiles", SET_OBJECT, false, NULL},
    {"profiles.*", SET_OBJECT, false, NULL},
    {"profiles.*.provider", SET_ID, true, "providers"},
    {"profiles.*.model", SET_ID, true, NULL},
    {"profiles.*.system-prompt", SET_ID, false, "prompts"},
    {"profiles.*.agents", SET_ARRAY, false, "agents"},
    {"profiles.*.limits", SET_OBJECT, false, NULL},
    {"prompts", SET_OBJECT, false, NULL},
    {"prompts.*", SET_OBJECT, false, NULL},
    {"prompts.*.file", SET_TEXT, true, NULL},
    {"agents", SET_OBJECT, false, NULL},
    {"agents.*", SET_OBJECT, false, NULL},
    {"agents.*.description", SET_TEXT, true, NULL},
    {"agents.*.instructions", SET_TEXT, true, NULL},
    {"agents.*.preferred-models", SET_ARRAY, false, "models"},
    {"agents.*.tools", SET_ARRAY, false, NULL},
    {"defaults", SET_OBJECT, false, NULL},
    {"defaults.profile", SET_ID, false, "profiles"},
    {"defaults.limits", SET_OBJECT, false, NULL},
    EXECUTION_LIMITS(LIMIT_FIELDS)
    {"defaults.tool-policy", SET_TEXT, false, NULL},
    {"defaults.workspace", SET_TEXT, false, NULL},
    {"defaults.store", SET_OBJECT, false, NULL},
    {"defaults.store.mode", SET_TEXT, false, NULL},
    {"defaults.store.directory", SET_TEXT, false, NULL},
    {"defaults.jobs", SET_OBJECT, false, NULL},
    {"defaults.jobs.timeout-ms", SET_UINT, false, NULL},
    {"defaults.jobs.max-retained", SET_UINT, false, NULL},
    {"defaults.jobs.output-bytes", SET_UINT, false, NULL},
};
#undef MODEL_FIELDS
#undef LIMIT_FIELDS

#define SETTINGS_JSON_CAP (16U * 1024U * 1024U)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

bool cog_settings_v1_id(const char *s, size_t length)
{
    if (!length || length >= COG_SETTINGS_NAME_CAPACITY || *s < 'a' || *s > 'z')
        return false;
    return strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_-") >= length;
}

const char *cog_settings_v1_match(const char *pattern, const char *path)
{
    while (*path) {
        size_t n = strcspn(path, "."), m = strcspn(pattern, ".");
        if (*pattern == '*') {
            if (!cog_settings_v1_id(path, n)) return NULL;
        } else if (!n || n != m || strncmp(pattern, path, n)) return NULL;
        path += n;
        pattern += m;
        if (*path && (!*pattern || !path[1])) return NULL;
        if (*path) ++path;
        if (*pattern) ++pattern;
    }
    return pattern;
}

const struct settings_field *cog_settings_v1_field(const char *path)
{
    for (size_t i = 0; i < ARRAY_SIZE(schema); ++i) {
        const char *rest = cog_settings_v1_match(schema[i].pattern, path);
        if (rest && !*rest) return &schema[i];
    }
    return NULL;
}

bool cog_settings_v1_tree(const cog_config_txn_t *txn)
{
    const char *version;
    return cog_config_get(txn, "schema-version", &version) == COG_OK;
}

static cog_result_t join_path(char key[KEY_CAP], const char *parent, const char *child)
{
    int n = snprintf(key, KEY_CAP, "%s%s%s", parent, *parent ? "." : "", child);
    return n < 0 || n >= KEY_CAP ? COG_ERROR_LIMIT : COG_OK;
}

static bool offering(const struct settings_field *field)
{
    return strcmp(field->pattern, "providers.*.models.*") == 0;
}

static bool string_ok(yyjson_val *node)
{
    const char *text = yyjson_get_str(node);
    return text && yyjson_get_len(node) < VALUE_CAP && strlen(text) == yyjson_get_len(node);
}

static bool array_ok(yyjson_val *array)
{
    if (!yyjson_is_arr(array)) return false;
    size_t index, count;
    yyjson_val *item;
    yyjson_arr_foreach(array, index, count, item)
        if (!string_ok(item)) return false;
    return true;
}

cog_result_t cog_settings_visit_array(const char *value, cog_settings_visit_fn visit, void *user)
{
    if (!value || !visit) return COG_ERROR_NULL_PTR;
    if (strlen(value) >= VALUE_CAP) return COG_ERROR_LIMIT;
    yyjson_doc *document = yyjson_read(value, strlen(value), 0);
    yyjson_val *array = yyjson_doc_get_root(document), *item;
    size_t index, count;
    cog_result_t rc = COG_ERROR_INVALID_ARG;
    if (array_ok(array)) {
        rc = COG_OK;
        yyjson_arr_foreach(array, index, count, item) {
            rc = visit(user, NULL, yyjson_get_str(item));
            if (rc != COG_OK) break;
        }
    }
    yyjson_doc_free(document);
    return rc;
}

static cog_result_t set_value(cog_config_txn_t *txn, const char *path,
    const struct settings_field *field, const char *value)
{
    cog_result_t rc = cog_config_set(txn, path, value);
    if (rc == COG_OK && field->kind != SET_OBJECT &&
        !strncmp(field->pattern, "providers.*.models.*.", sizeof("providers.*.models.*.") - 1U)) {
        char parent[KEY_CAP];
        size_t length = (size_t)(strrchr(path, '.') - path);
        memcpy(parent, path, length);
        parent[length] = '\0';
        rc = cog_config_set(txn, parent, "{}");
    }
    return rc;
}

cog_result_t cog_settings_v1_stage_value(cog_config_txn_t *txn, const char *path, const char *value)
{
    const struct settings_field *field = cog_settings_v1_field(path);
    if (!field || !*value || strlen(value) >= VALUE_CAP) return COG_ERROR_INVALID_ARG;
    if (field->kind == SET_OBJECT && strcmp(value, "{}")) return COG_ERROR_INVALID_ARG;
    if (field->kind == SET_UINT) {
        uintmax_t number;
        if (cog_settings_v1_number(value, 0, UINT64_MAX, &number) == COG_OK) {
            char canonical[32];
            (void)snprintf(canonical, sizeof(canonical), "%" PRIuMAX, number);
            return set_value(txn, path, field, canonical);
        }
    }
    if (field->kind != SET_ARRAY) return set_value(txn, path, field, value);

    yyjson_doc *document = yyjson_read(value, strlen(value), 0);
    yyjson_val *array = yyjson_doc_get_root(document);
    cog_result_t rc = COG_ERROR_INVALID_ARG;
    if (array_ok(array)) {
        size_t length;
        char *canonical = yyjson_val_write(array, 0, &length);
        rc = !canonical ? COG_ERROR_NOMEM : length >= VALUE_CAP ? COG_ERROR_LIMIT :
            set_value(txn, path, field, canonical);
        free(canonical);
    }
    yyjson_doc_free(document);
    return rc;
}

cog_result_t cog_settings_v1_number(const char *value, uintmax_t minimum, uintmax_t maximum,
    uintmax_t *out)
{
    uintmax_t number = 0;
    if (!*value) return COG_ERROR_INVALID_ARG;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9') return COG_ERROR_INVALID_ARG;
        unsigned digit = (unsigned)(*value - '0');
        if (digit > maximum || number > (maximum - digit) / 10U) return COG_ERROR_LIMIT;
        number = number * 10U + digit;
    }
    if (number < minimum) return COG_ERROR_LIMIT;
    if (out) *out = number;
    return COG_OK;
}

bool cog_settings_v1_relative_path(const char *path)
{
    if (!*path || strlen(path) >= VALUE_CAP || strchr(path, '\\')) return false;
    do {
        size_t length = strcspn(path, "/");
        if (!length || (length == 1 && *path == '.') ||
            (length == 2 && path[0] == '.' && path[1] == '.')) return false;
        path += length;
        if (!*path) return true;
        ++path;
    } while (true);
}

static bool reference_exists(const cog_config_txn_t *txn, const char *collection, const char *id)
{
    char path[KEY_CAP];
    size_t children;
    return cog_settings_v1_id(id, strlen(id)) && join_path(path, collection, id) == COG_OK &&
        cog_config_list(txn, path, NULL, 0, &children) == COG_OK;
}

static bool env_ref(const char *value)
{
    static const char first[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_";
    static const char rest[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789";
    return !strncmp(value, "env:", 4) && value[4] && strchr(first, value[4]) &&
        strspn(value + 5, rest) == strlen(value + 5);
}

static cog_settings_tool_calls_t tool_calls(const char *value)
{
    if (!strcmp(value, "parallel")) return COG_SETTINGS_TOOL_CALLS_PARALLEL;
    if (!strcmp(value, "single")) return COG_SETTINGS_TOOL_CALLS_SINGLE;
    if (!strcmp(value, "none")) return COG_SETTINGS_TOOL_CALLS_NONE;
    return COG_SETTINGS_TOOL_CALLS_UNSPECIFIED;
}

static cog_result_t validate_number(const char *path, const char *value)
{
    const char *leaf = strrchr(path, '.');
    if (!leaf) return !strcmp(value, "1") ? COG_OK : COG_ERROR_UNSUPPORTED;
    ++leaf;
#define VALIDATE_LIMIT(name, member, bytes, zero, ceiling) \
    if (!strcmp(leaf, name)) return cog_settings_v1_number(value, zero ? 0U : 1U, ceiling, NULL);
    EXECUTION_LIMITS(VALIDATE_LIMIT)
#undef VALIDATE_LIMIT
    if (!strcmp(leaf, "max-retained")) return cog_settings_v1_number(value, 1, 64, NULL);
    if (!strcmp(leaf, "output-bytes")) return cog_settings_v1_number(value, 1, SIZE_MAX - 512U, NULL);
    return cog_settings_v1_number(value, strcmp(leaf, "timeout-ms") ? 1U : 0U, UINT32_MAX, NULL);
}

static cog_result_t validate_array(const cog_config_txn_t *txn, const struct settings_field *field,
    const char *value)
{
    yyjson_doc *document = yyjson_read(value, strlen(value), 0);
    yyjson_val *array = yyjson_doc_get_root(document);
    cog_result_t rc = COG_ERROR_INVALID_ARG;
    if (!array_ok(array)) goto done;
    if (!strcmp(field->pattern, "profiles.*.agents") &&
        yyjson_get_len(array) > COG_SETTINGS_PROFILE_AGENTS_MAX) {
        rc = COG_ERROR_LIMIT;
        goto done;
    }
    if (field->reference && !strcmp(field->reference, "models") && !yyjson_get_len(array)) goto done;

    const char *leaf = strrchr(field->pattern, '.') + 1;
    bool modality = !strcmp(leaf, "input-modalities") || !strcmp(leaf, "output-modalities");
    yyjson_arr_iter iter = yyjson_arr_iter_with(array);
    yyjson_val *item;
    while ((item = yyjson_arr_iter_next(&iter))) {
        const char *text = yyjson_get_str(item);
        if (modality && !cog_model_modality_capability(text, strlen(text), false)) goto done;
        if (!*text || (field->reference && !reference_exists(txn, field->reference, text)))
            goto done;
        yyjson_arr_iter rest = iter;
        yyjson_val *other;
        while ((other = yyjson_arr_iter_next(&rest))) {
            if (!strcmp(text, yyjson_get_str(other))) goto done;
        }
    }
    rc = COG_OK;
done:
    yyjson_doc_free(document);
    return rc;
}

static cog_result_t lookup_value(const cog_config_txn_t *txn, const char *path,
    const char *leaf, const char **value)
{
    char key[KEY_CAP];
    cog_result_t rc = join_path(key, path, leaf);
    return rc == COG_OK ? cog_config_get(txn, key, value) : rc;
}

static cog_result_t validate_scalar(const cog_config_txn_t *txn, const char *parent,
    const char *path, const struct settings_field *field, const char *value)
{
    if (field->kind == SET_UINT) return validate_number(path, value);
    if (field->kind == SET_ARRAY) return validate_array(txn, field, value);
    if (field->kind == SET_ID) {
        if (field->reference)
            return reference_exists(txn, field->reference, value) ? COG_OK : COG_ERROR_INVALID_ARG;
        const char *provider;
        char models[KEY_CAP];
        if (lookup_value(txn, parent, "provider", &provider) != COG_OK)
            return COG_ERROR_INVALID_ARG;
        int n = snprintf(models, sizeof(models), "providers.%s.models", provider);
        return n >= 0 && n < KEY_CAP && reference_exists(txn, models, value) ?
            COG_OK : COG_ERROR_INVALID_ARG;
    }
    if (!*value) return COG_ERROR_INVALID_ARG;
    const char *key = strrchr(path, '.') + 1;
    if (!strcmp(key, "protocol"))
        return !strcmp(value, "openai.chat-completions") ||
            !strcmp(value, "openrouter.chat-completions") ? COG_OK : COG_ERROR_UNSUPPORTED;
    if (!strcmp(key, "base-url")) {
        const char *protocol;
        return lookup_value(txn, parent, "protocol", &protocol) == COG_OK &&
            cog_settings_contract_url_valid(protocol, value) ? COG_OK : COG_ERROR_INVALID_ARG;
    }
    if (!strcmp(key, "credential-ref") && !env_ref(value)) return COG_ERROR_INVALID_ARG;
    if (!strcmp(key, "tool-calls") && tool_calls(value) == COG_SETTINGS_TOOL_CALLS_UNSPECIFIED)
        return COG_ERROR_INVALID_ARG;
    if (!strcmp(key, "tool-policy") && strcmp(value, "ask") && strcmp(value, "deny") &&
        strcmp(value, "allow")) return COG_ERROR_INVALID_ARG;
    if (!strcmp(path, "defaults.store.mode") && strcmp(value, "durable") &&
        strcmp(value, "disabled")) return COG_ERROR_INVALID_ARG;
    if (!strcmp(key, "file") && !cog_settings_v1_relative_path(value)) return COG_ERROR_INVALID_ARG;
    if (!strcmp(key, "instructions")) {
        size_t length = strlen(value);
        if (length < 3 || strcmp(value + length - 3U, ".md") || !cog_settings_v1_relative_path(value))
            return COG_ERROR_INVALID_ARG;
    }
    return COG_OK;
}

static cog_result_t model_field(const cog_config_txn_t *txn, const char *base, const char *override,
    const char *key, const char **out)
{
    cog_result_t rc = override ? lookup_value(txn, override, key, out) : COG_ERROR_NOT_FOUND;
    return rc == COG_ERROR_NOT_FOUND ? lookup_value(txn, base, key, out) : rc;
}

static cog_result_t model_tokens(const cog_config_txn_t *txn, const char *base, const char *override,
    const char *key, uint32_t *out)
{
    const char *value;
    cog_result_t rc = model_field(txn, base, override, key, &value);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    uintmax_t number;
    if (rc == COG_OK) rc = cog_settings_v1_number(value, 1, UINT32_MAX, &number);
    if (rc == COG_OK) *out = (uint32_t)number;
    return rc;
}

static cog_result_t read_modality_list(const cog_config_txn_t *txn, const char *base,
    const char *override, bool output, uint16_t *flags)
{
    const char *value;
    cog_result_t rc = model_field(txn, base, override,
        output ? "output-modalities" : "input-modalities", &value);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    yyjson_doc *doc = yyjson_read(value, strlen(value), 0);
    yyjson_val *array = yyjson_doc_get_root(doc), *item;
    uint16_t bits = output ? COG_MODEL_OUTPUT_KNOWN : COG_MODEL_INPUT_KNOWN;
    size_t index, count;
    if (!array_ok(array)) rc = COG_ERROR_INVALID_ARG;
    yyjson_arr_foreach(array, index, count, item) {
        uint16_t bit = (uint16_t)cog_model_modality_capability(yyjson_get_str(item), yyjson_get_len(item), output);
        if (!bit || (bit & bits)) { rc = COG_ERROR_INVALID_ARG; break; }
        bits |= bit;
    }
    yyjson_doc_free(doc);
    if (rc == COG_OK) *flags |= bits;
    return rc;
}

static cog_result_t model_ceilings(const cog_config_txn_t *txn, const char *base,
    const char *override, uint32_t *context, uint32_t *output)
{
    cog_result_t rc = model_tokens(txn, base, override, "context-window-tokens", context);
    if (rc == COG_OK) rc = model_tokens(txn, base, override, "max-output-tokens", output);
    if (rc == COG_OK && *context && *output > *context) rc = COG_ERROR_INVALID_ARG;
    return rc;
}

cog_result_t cog_settings_v1_model(const cog_config_txn_t *txn, const char *provider, const char *model,
    cog_settings_profile_t *out, cog_settings_limit_layers_t *layers)
{
    if (!cog_settings_v1_id(model, strlen(model))) return COG_ERROR_INVALID_ARG;
    char base[KEY_CAP], override[KEY_CAP];
    cog_result_t rc = join_path(base, "models", model);
    if (rc != COG_OK) return rc;
    int n = snprintf(override, sizeof(override), "providers.%s.models.%s", provider, model);
    if (n < 0 || n >= KEY_CAP) return COG_ERROR_LIMIT;

    size_t count;
    rc = cog_config_list(txn, override, NULL, 0, &count);
    const char *value;
    if (rc == COG_OK) rc = model_field(txn, base, override, "service-id", &value);
    if (rc != COG_OK) return rc;
    memcpy(out->model, value, strlen(value) + 1U);
    if (layers) {
        rc = model_tokens(txn, base, NULL, "context-window-tokens", &layers->model_context_tokens);
        if (rc == COG_OK) rc = model_tokens(txn, base, NULL, "max-output-tokens", &layers->model_output_tokens);
        if (rc == COG_OK) rc = model_tokens(txn, override, NULL, "context-window-tokens", &layers->offering_context_tokens);
        if (rc == COG_OK) rc = model_tokens(txn, override, NULL, "max-output-tokens", &layers->offering_output_tokens);
        if (rc != COG_OK) return rc;
    }
    rc = model_ceilings(txn, base, override, &out->context_window_tokens,
        &out->max_model_output_tokens);
    if (rc != COG_OK) return rc;
    rc = read_modality_list(txn, base, override, false, &out->model_modalities);
    if (rc == COG_OK) rc = read_modality_list(txn, base, override, true, &out->model_modalities);
    if (rc != COG_OK) return rc;
    rc = model_field(txn, base, override, "tool-calls", &value);
    if (rc == COG_OK) {
        out->tool_calls = tool_calls(value);
        out->parallel_tool_calls_set = out->tool_calls != COG_SETTINGS_TOOL_CALLS_UNSPECIFIED;
        out->parallel_tool_calls = out->tool_calls == COG_SETTINGS_TOOL_CALLS_PARALLEL;
    }
    return rc == COG_ERROR_NOT_FOUND ? COG_OK : rc;
}

static cog_result_t validate_model(const cog_config_txn_t *txn, const char *path,
    const struct settings_field *field, char invalid[KEY_CAP])
{
    bool override = offering(field);
    if (!override && strcmp(field->pattern, "models.*")) return COG_OK;
    char base[KEY_CAP];
    const char *id = strrchr(path, '.') + 1;
    if (!reference_exists(txn, "models", id)) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = join_path(base, "models", id);
    uint32_t context = 0, output = 0;
    if (rc == COG_OK) rc = model_ceilings(txn, base, override ? path : NULL, &context, &output);
    if (rc != COG_OK) {
        const char *unused;
        const char *leaf = "max-output-tokens";
        if (override && lookup_value(txn, path, leaf, &unused) == COG_ERROR_NOT_FOUND)
            leaf = "context-window-tokens";
        (void)join_path(invalid, path, leaf);
    }
    return rc;
}

static cog_result_t validate_children(const cog_config_txn_t *txn, const char *parent,
    char invalid[KEY_CAP])
{
    for (size_t i = 0; i < ARRAY_SIZE(schema); ++i) {
        if (!schema[i].required) continue;
        const char *child = cog_settings_v1_match(schema[i].pattern, parent);
        if (!child || !*child || strchr(child, '.')) continue;
        const char *value;
        if (lookup_value(txn, parent, child, &value) != COG_OK) {
            (void)join_path(invalid, parent, child);
            return COG_ERROR_INVALID_ARG;
        }
    }
    const char *children[CHILD_CAP];
    size_t count = 0;
    cog_result_t rc = cog_config_list(txn, parent, children, CHILD_CAP, &count);
    for (size_t i = 0; rc == COG_OK && i < count; ++i) {
        char path[KEY_CAP];
        rc = join_path(path, parent, children[i]);
        if (rc != COG_OK) break;
        memcpy(invalid, path, strlen(path) + 1U);
        const struct settings_field *field = cog_settings_v1_field(path);
        if (!field) return COG_ERROR_INVALID_ARG;
        const char *value;
        if (field->kind == SET_OBJECT) {
            cog_result_t marker = cog_config_get(txn, path, &value);
            if (marker == COG_OK && strcmp(value, "{}")) return COG_ERROR_INVALID_ARG;
            if (marker != COG_OK && marker != COG_ERROR_NOT_FOUND) return marker;
            rc = validate_children(txn, path, invalid);
            if (rc == COG_OK) {
                memcpy(invalid, path, strlen(path) + 1U);
                rc = validate_model(txn, path, field, invalid);
            }
        } else {
            rc = cog_config_get(txn, path, &value);
            if (rc == COG_OK) rc = validate_scalar(txn, parent, path, field, value);
        }
    }
    return rc;
}

cog_result_t cog_settings_v1_validate(const cog_config_txn_t *txn, char invalid[KEY_CAP])
{
    cog_result_t rc = validate_children(txn, "", invalid);
    if (rc == COG_OK) *invalid = '\0';
    return rc;
}

/* JSON Schema accepts numbers such as 1.0 and 1e1 as integers. Check the
 * decimal spelling so floating-point rounding cannot admit a fraction. */
static cog_result_t json_integer(yyjson_val *node, uintmax_t *out)
{
    const char *raw = yyjson_get_raw(node);
    size_t length = yyjson_get_len(node);
    if (!raw) return COG_ERROR_INVALID_ARG;
    if (length >= VALUE_CAP) return COG_ERROR_LIMIT;
    const char *end = raw + length;
    bool negative = *raw == '-';
    const char *mantissa = raw + (negative ? 1 : 0);
    const char *p = mantissa;
    size_t digits = 0, fraction = 0, first = SIZE_MAX, last = 0;
    bool after_point = false;
    while (p < end && *p != 'e' && *p != 'E') {
        if (*p == '.') {
            after_point = true;
        } else {
            if (*p != '0') {
                if (first == SIZE_MAX) first = digits;
                last = digits;
            }
            ++digits;
            if (after_point) ++fraction;
        }
        ++p;
    }
    const char *mantissa_end = p;
    if (first == SIZE_MAX) {
        *out = 0;
        return COG_OK;
    }
    if (negative) return COG_ERROR_INVALID_ARG;
    int exponent = 0;
    if (p < end) {
        ++p;
        bool inverse = *p == '-';
        if (*p == '+' || inverse) ++p;
        while (p < end && exponent < VALUE_CAP * 2)
            exponent = exponent * 10 + (*p++ - '0');
        if (inverse) exponent = -exponent;
    }
    int integer_digits = (int)(digits - fraction) + exponent;
    if (integer_digits <= (int)last) return COG_ERROR_INVALID_ARG;
    if (integer_digits - (int)first > 20) return COG_ERROR_LIMIT;

    char canonical[21];
    size_t used = 0;
    digits = 0;
    for (p = mantissa; p < mantissa_end && digits < (size_t)integer_digits; ++p) {
        if (*p == '.') continue;
        if (digits++ >= first) canonical[used++] = *p;
    }
    while (digits++ < (size_t)integer_digits) canonical[used++] = '0';
    canonical[used] = '\0';
    return cog_settings_v1_number(canonical, 0, UINT64_MAX, out);
}

static cog_result_t import_json(cog_config_txn_t *txn, yyjson_val *object, const char *parent,
    char invalid[KEY_CAP])
{
    yyjson_obj_iter iter = yyjson_obj_iter_with(object);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&iter))) {
        const char *name = yyjson_get_str(key);
        char path[KEY_CAP];
        if (!string_ok(key) || !*name || strchr(name, '.')) return COG_ERROR_INVALID_ARG;
        cog_result_t rc = join_path(path, parent, name);
        if (rc != COG_OK) return rc;
        memcpy(invalid, path, strlen(path) + 1U);
        const struct settings_field *field = cog_settings_v1_field(path);
        if (!field) return COG_ERROR_INVALID_ARG;

        /* An object, leaf, and even an empty object leave evidence in the trie. */
        size_t children;
        if (cog_config_list(txn, path, NULL, 0, &children) == COG_OK) return COG_ERROR_INVALID_ARG;

        yyjson_val *node = yyjson_obj_iter_get_val(key);
        if (field->kind == SET_OBJECT) {
            if (!yyjson_is_obj(node)) return COG_ERROR_INVALID_ARG;
            if (!yyjson_get_len(node) || offering(field))
                rc = set_value(txn, path, field, "{}");
            if (rc == COG_OK) rc = import_json(txn, node, path, invalid);
        } else if (field->kind == SET_UINT) {
            uintmax_t integer;
            rc = json_integer(node, &integer);
            if (rc != COG_OK) return rc;
            char value[32];
            (void)snprintf(value, sizeof(value), "%" PRIuMAX, integer);
            rc = set_value(txn, path, field, value);
        } else if (field->kind == SET_ARRAY) {
            if (!array_ok(node)) return COG_ERROR_INVALID_ARG;
            size_t length;
            char *value = yyjson_val_write(node, 0, &length);
            rc = !value ? COG_ERROR_NOMEM : length >= VALUE_CAP ? COG_ERROR_LIMIT :
                set_value(txn, path, field, value);
            free(value);
        } else {
            if (!string_ok(node)) return COG_ERROR_INVALID_ARG;
            rc = set_value(txn, path, field, yyjson_get_str(node));
        }
        if (rc != COG_OK) return rc;
    }
    return COG_OK;
}

cog_result_t cog_settings_v1_load(int directory, cog_config_txn_t *txn, char invalid[KEY_CAP])
{
    int fd = openat(directory, "settings.json", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    struct stat status;
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        close(fd);
        return COG_ERROR_IO;
    }

    if (status.st_size <= 0 || (uintmax_t)status.st_size >= SETTINGS_JSON_CAP) {
        close(fd);
        return COG_ERROR_INVALID_ARG;
    }

    FILE *file = fdopen(fd, "r");
    if (!file) {
        close(fd);
        return COG_ERROR_IO;
    }
    size_t capacity = (size_t)status.st_size;
    char *bytes = malloc(capacity);
    if (!bytes) {
        fclose(file);
        return COG_ERROR_NOMEM;
    }
    cog_result_t rc = COG_OK;
    if (fread(bytes, 1, capacity, file) != capacity || fgetc(file) != EOF || ferror(file))
        rc = COG_ERROR_IO;
    if (fclose(file) && rc == COG_OK) rc = COG_ERROR_IO;
    yyjson_doc *document = rc == COG_OK ? yyjson_read(bytes, capacity, YYJSON_READ_NUMBER_AS_RAW) : NULL;
    free(bytes);
    yyjson_val *object = yyjson_doc_get_root(document);
    if (rc == COG_OK)
        rc = yyjson_is_obj(object) ? import_json(txn, object, "", invalid) : COG_ERROR_INVALID_ARG;
    yyjson_doc_free(document);
    return rc == COG_OK ? cog_settings_v1_validate(txn, invalid) : rc;
}

static cog_result_t export_json(const cog_config_txn_t *txn, yyjson_mut_doc *document,
    yyjson_mut_val *object, const char *parent)
{
    const char *children[CHILD_CAP];
    size_t count = 0;
    cog_result_t rc = cog_config_list(txn, parent, children, CHILD_CAP, &count);
    for (size_t i = 0; rc == COG_OK && i < count; ++i) {
        char path[KEY_CAP];
        rc = join_path(path, parent, children[i]);
        if (rc != COG_OK) break;
        const struct settings_field *field = cog_settings_v1_field(path);
        if (!field) return COG_ERROR_INVALID_ARG;

        yyjson_mut_val *node = NULL;
        if (field->kind == SET_OBJECT) {
            node = yyjson_mut_obj(document);
            if (!node) return COG_ERROR_NOMEM;
            rc = export_json(txn, document, node, path);
            if (rc != COG_OK) break;
        } else {
            const char *value;
            rc = cog_config_get(txn, path, &value);
            if (rc != COG_OK) break;
            if (field->kind == SET_UINT) {
                uintmax_t number;
                rc = cog_settings_v1_number(value, 0, UINT64_MAX, &number);
                if (rc != COG_OK) break;
                node = yyjson_mut_uint(document, (uint64_t)number);
            } else if (field->kind == SET_ARRAY) {
                yyjson_doc *array = yyjson_read(value, strlen(value), 0);
                node = yyjson_val_mut_copy(document, yyjson_doc_get_root(array));
                yyjson_doc_free(array);
            } else {
                node = yyjson_mut_strcpy(document, value);
            }
        }

        yyjson_mut_val *key = yyjson_mut_strcpy(document, children[i]);
        if (!key || !node || !yyjson_mut_obj_add(object, key, node))
            return COG_ERROR_NOMEM;
    }
    return rc;
}

cog_result_t cog_settings_v1_write(FILE *file, const cog_config_txn_t *txn)
{
    yyjson_mut_doc *document = yyjson_mut_doc_new(NULL);
    if (!document) return COG_ERROR_NOMEM;
    yyjson_mut_val *object = yyjson_mut_obj(document);
    yyjson_mut_doc_set_root(document, object);
    cog_result_t rc = object ? export_json(txn, document, object, "") : COG_ERROR_NOMEM;
    if (rc == COG_OK && !yyjson_mut_write_fp(file, document, YYJSON_WRITE_PRETTY_TWO_SPACES |
        YYJSON_WRITE_NEWLINE_AT_END, NULL, NULL)) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        long size = ftell(file);
        if (size < 0) rc = COG_ERROR_IO;
        else if ((uintmax_t)size >= SETTINGS_JSON_CAP) rc = COG_ERROR_LIMIT;
    }
    yyjson_mut_doc_free(document);
    return rc;
}

cog_result_t cog_settings_v1_quote(FILE *file, const char *path, const char *value)
{
    yyjson_mut_doc *document = yyjson_mut_doc_new(NULL);
    if (!document) return COG_ERROR_NOMEM;
    yyjson_mut_val *string = yyjson_mut_str(document, value);
    cog_result_t rc = COG_OK;
    if (!string) rc = COG_ERROR_NOMEM;
    else if (fprintf(file, "%s := ", path) < 0 ||
        !yyjson_mut_val_write_fp(file, string, YYJSON_WRITE_NEWLINE_AT_END, NULL, NULL))
        rc = COG_ERROR_IO;
    yyjson_mut_doc_free(document);
    return rc;
}

cog_result_t cog_settings_v1_unquote(const char *input, char output[VALUE_CAP])
{
    yyjson_doc *document = yyjson_read(input, strlen(input), 0);
    yyjson_val *string = yyjson_doc_get_root(document);
    bool valid = string_ok(string);
    if (valid) memcpy(output, yyjson_get_str(string), yyjson_get_len(string) + 1U);
    yyjson_doc_free(document);
    return valid ? COG_OK : COG_ERROR_INVALID_ARG;
}

cog_result_t cog_settings_v1_list(const cog_config_txn_t *txn, const char *path,
    cog_settings_visit_fn visit, void *user)
{
    const struct settings_field *field = cog_settings_v1_field(path);
    const char *target = field ? field->reference : NULL;
    char offered[KEY_CAP];
    if (field && !strcmp(field->pattern, "profiles.*.model")) {
        size_t length = (size_t)(strrchr(path, '.') - path);
        char profile[KEY_CAP];
        memcpy(profile, path, length);
        profile[length] = '\0';
        const char *provider;
        if (lookup_value(txn, profile, "provider", &provider) != COG_OK) return COG_OK;
        int n = snprintf(offered, sizeof(offered), "providers.%s.models", provider);
        if (n < 0 || n >= KEY_CAP) return COG_ERROR_LIMIT;
        target = offered;
    }
    if (!target) {
        if (*path && !field) return COG_ERROR_NOT_FOUND;
        if (field && field->kind != SET_OBJECT) return COG_OK;
        for (size_t i = 0; i < ARRAY_SIZE(schema); ++i) {
            const char *child = cog_settings_v1_match(schema[i].pattern, path);
            if (!child || !*child || strchr(child, '.')) continue;
            if (*child == '*') {
                target = path;
                break;
            }
            cog_result_t rc = visit(user, child, NULL);
            if (rc != COG_OK) return rc;
        }
    }
    if (!target) return COG_OK;
    const char *children[CHILD_CAP];
    size_t count = 0;
    cog_result_t rc = cog_config_list(txn, target, children, CHILD_CAP, &count);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    for (size_t i = 0; rc == COG_OK && i < count; ++i)
        rc = visit(user, children[i], NULL);
    return rc;
}

static bool preview_path_allowed(const char *path)
{
    if (!cog_settings_v1_relative_path(path) || !strcmp(path, "settings.json") ||
        !strcmp(path, "settings.conf")) return false;
    size_t length = strlen(path);
    if (!strchr(path, '/') && !strncmp(path, "draft-", 6U) && length >= 11U &&
        !strcmp(path + length - 5U, ".conf")) return false;
    return *path != '.' && !strstr(path, "/.");
}

static bool preview_utf8(const char *text)
{
    yyjson_mut_doc *document = yyjson_mut_doc_new(NULL);
    if (!document) return false;
    yyjson_mut_val *string = yyjson_mut_str(document, text);
    char *encoded = string ? yyjson_mut_val_write(string, 0, NULL) : NULL;
    bool valid = encoded != NULL;
    free(encoded);
    yyjson_mut_doc_free(document);
    return valid;
}

cog_result_t cog_settings_read_prompt(const char *directory, const char *relative_path,
    char *output, size_t capacity, size_t *length)
{
    if (length) *length = 0;
    if (!directory || !relative_path || !output || !length) return COG_ERROR_NULL_PTR;
    if (!capacity || !preview_path_allowed(relative_path)) return COG_ERROR_INVALID_ARG;

    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    char path[VALUE_CAP];
    memcpy(path, relative_path, strlen(relative_path) + 1U);
    char *segment = path, *next;
    do {
        next = strchr(segment, '/');
        if (next) *next = '\0';
        int child = openat(fd, segment, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
            (next ? O_DIRECTORY : 0));
        int status = errno;
        close(fd);
        if (child < 0) return status == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
        fd = child;
        if (next) segment = next + 1;
    } while (next);

    struct stat status;
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        close(fd);
        return COG_ERROR_IO;
    }
    if ((uintmax_t)status.st_size >= capacity) {
        close(fd);
        return COG_ERROR_LIMIT;
    }
    FILE *file = fdopen(fd, "r");
    if (!file) {
        close(fd);
        return COG_ERROR_IO;
    }
    size_t used = fread(output, 1, capacity - 1U, file);
    int extra = fgetc(file);
    cog_result_t rc = ferror(file) ? COG_ERROR_IO :
        extra != EOF ? COG_ERROR_LIMIT : COG_OK;
    if (fclose(file) && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK && memchr(output, 0, used)) rc = COG_ERROR_INVALID_ARG;
    if (rc == COG_OK) {
        output[used] = '\0';
        if (!preview_utf8(output)) return COG_ERROR_INVALID_ARG;
        *length = used;
    }
    return rc;
}
