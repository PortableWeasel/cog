#define _POSIX_C_SOURCE 200809L
#include <cog/settings.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const char *const offering = "providers.local.models.basic";
static const char *const override = "providers.local.models.basic.service-id";

static void write_file(const char *directory, const char *name, const char *text)
{
    char path[512];
    CHECK(snprintf(path, sizeof(path), "%s/%s", directory, name) > 0);
    FILE *file = fopen(path, "w");
    CHECK(file && fputs(text, file) >= 0 && !fclose(file));
}

static void remove_file(const char *directory, const char *name)
{
    char path[512];
    CHECK(snprintf(path, sizeof(path), "%s/%s", directory, name) > 0);
    CHECK(unlink(path) == 0);
}

static void expect(cog_settings_t *editor, const char *key, const char *text)
{
    const char *value;
    CHECK(cog_settings_get(editor, key, &value) == COG_OK);
    CHECK(!strcmp(text, value));
}

static void exercise_editor(const char *directory)
{
    static const cog_settings_assignment_t candidate[] = {
        {"schema-version", "1"},
        {"models.basic.service-id", "example/basic.v1"},
        {"models.basic.max-output-tokens", "32"},
        {"models.basic.context-window-tokens", "128"},
        {"models.fast.service-id", "other/fast.2"},
        {"models.fast.tool-calls", "single"},
        {"providers.local.protocol", "openai.chat-completions"},
        {"providers.local.base-url", "http://127.0.0.1:9000/v1"},
        {"providers.local.models.basic.service-id", "override/model.1"},
        {"providers.local.models.fast", "{}"},
        {"profiles.selected.provider", "local"},
        {"profiles.selected.model", "basic"},
        {"profiles.selected.agents", "[ \"reader\", \"writer\" ]"},
        {"agents.reader.instructions", "reader.md"},
        {"agents.reader.description", " First\nSecond\t "},
        {"agents.reader.preferred-models", "[\"fast\", \"basic\"]"},
        {"agents.writer.instructions", "writer.md"},
        {"agents.writer.description", "Writer"},
        {"agents.writer.tools", "[\"write\"]"},
        {"defaults.profile", "selected"},
        {"defaults.jobs.timeout-ms", "0"},
        {"defaults.limits.max-retries", "00"},
        {"profiles.selected.limits.max-output-tokens", "20"},
    };
    cog_settings_t *editor = NULL;
    CHECK(cog_settings_open(&editor, directory, "draft") == COG_OK);
    CHECK(cog_settings_set_many(editor, candidate, sizeof(candidate) / sizeof(candidate[0])) == COG_OK);
    CHECK(cog_settings_delete(editor, "schema-version") == COG_ERROR_INVALID_ARG);
    CHECK(!strcmp(cog_settings_invalid_field(editor), "schema-version"));
    cog_settings_close(editor);
    CHECK(cog_settings_open(&editor, directory, "draft") == COG_OK);
    expect(editor, offering, "{}");
    expect(editor, override, "override/model.1");
    expect(editor, "profiles.selected.agents", "[\"reader\",\"writer\"]");
    expect(editor, "agents.reader.description", " First\nSecond\t ");
    expect(editor, "defaults.limits.max-retries", "0");
    CHECK(cog_settings_validate(editor) == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_OK);
    CHECK(cog_settings_delete(editor, override) == COG_OK);
    expect(editor, offering, "{}");
    CHECK(cog_settings_commit(editor) == COG_OK);

    CHECK(cog_settings_set(editor, "providers.local.models.basic.max-output-tokens", "129") == COG_OK);
    CHECK(cog_settings_validate(editor) == COG_ERROR_INVALID_ARG);
    CHECK(!strcmp(cog_settings_invalid_field(editor), "providers.local.models.basic.max-output-tokens"));
    CHECK(cog_settings_revert(editor) == COG_OK);
    CHECK(cog_settings_delete(editor, offering) == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_ERROR_INVALID_ARG);
    CHECK(!strcmp(cog_settings_invalid_field(editor), "profiles.selected.model"));
    CHECK(cog_settings_revert(editor) == COG_OK);
    CHECK(cog_settings_set(editor, "profiles.selected.agents", "[\"reader\",\"reader\"]") == COG_OK);
    CHECK(cog_settings_validate(editor) == COG_ERROR_INVALID_ARG);
    CHECK(!strcmp(cog_settings_invalid_field(editor), "profiles.selected.agents"));
    CHECK(cog_settings_revert(editor) == COG_OK);
    CHECK(cog_settings_set(editor, "defaults.limits.max-retries", "-1") == COG_OK);
    CHECK(cog_settings_validate(editor) == COG_ERROR_INVALID_ARG);
    CHECK(!strcmp(cog_settings_invalid_field(editor), "defaults.limits.max-retries"));
    CHECK(cog_settings_revert(editor) == COG_OK);

    cog_settings_profile_t *profile = malloc(sizeof(*profile));
    CHECK(profile != NULL);
    CHECK(cog_settings_resolve_profile(directory, NULL, NULL, profile) == COG_OK);
    CHECK(!strcmp(profile->model, "other/fast.2"));
    CHECK(profile->schema_version == 1 && profile->tool_calls == COG_SETTINGS_TOOL_CALLS_SINGLE);
    CHECK(profile->limits.retries_set && profile->limits.max_retries == 0);
    CHECK(profile->limits.max_output_tokens == 20 && profile->job_timeout_set && !profile->job_timeout_ms);
    CHECK(profile->agent_count == 2 && !strcmp(profile->agents[0].name, "reader"));
    CHECK(!strcmp(profile->agents[1].tools, "[\"write\"]"));
    CHECK(cog_settings_resolve_profile(directory, "selected", NULL, profile) == COG_OK);
    CHECK(!strcmp(profile->model, "example/basic.v1"));
    CHECK(profile->max_model_output_tokens == 32 && profile->context_window_tokens == 128);
    CHECK(cog_settings_resolve_profile(directory, NULL, "unavailable", profile) == COG_ERROR_NOT_FOUND);
    CHECK(cog_settings_resolve_defaults(directory, profile) == COG_OK);
    CHECK(!strcmp(profile->profile_name, "selected") && !profile->provider_name[0]);
    free(profile);

    CHECK(cog_settings_set(editor, "defaults.workspace", "/old") == COG_OK);
    cog_settings_close(editor);
    CHECK(cog_settings_open(&editor, directory, "other") == COG_OK);
    CHECK(cog_settings_set(editor, "defaults.workspace", "/new") == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_OK);
    cog_settings_close(editor);
    CHECK(cog_settings_open(&editor, directory, "draft") == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_ERROR_AGAIN);
    CHECK(cog_settings_revert(editor) == COG_OK);
    expect(editor, "defaults.workspace", "/new");
    cog_settings_close(editor);
}

static void exercise_files(const char *directory)
{
    static const char *const invalid[] = {
        "{\"schema-version\":1,\"schema-version\":1}",
        "{\"schema-version\":1,\"models\":{},\"models\":{}}",
        "{\"schema-version\":1.0000000000000000000001}",
        "{\"schema-version\":1,\"models\":{\"bad.id\":{\"service-id\":\"wire\"}}}",
        "{\"schema-version\":1,\"providers\":{\"no-url\":{\"protocol\":\"openai.chat-completions\"}}}",
        "{\"schema-version\":1,\"defaults\":{\"limits\":{\"max-retries\":\"0\"}}}",
        "{\"schema-version\":1,\"profiles\":{\"missing\":{}}}",
        "{\"schema-version\":1,\"providers\":{\"bad\":{\"protocol\":\"openrouter.chat-completions\",\"base-url\":\"http://example.com\"}}}",
    };
    cog_config_tree_t *tree = NULL;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        write_file(directory, "settings.json", invalid[i]);
        CHECK(cog_settings_load_committed(directory, &tree) == COG_ERROR_INVALID_ARG);
        CHECK(tree == NULL);
    }
    write_file(directory, "settings.json", "{\"schema-version\":10e-1,\"prompts\":{\"note\":{\"file\":\"note.md\"}}}");
    write_file(directory, "settings.conf", "# revision 1\nprompts.old.file = old.md\n");
    write_file(directory, "note.md", "# A prompt\n\nUse a concise response.\n");
    CHECK(cog_settings_load_committed(directory, &tree) == COG_OK);
    cog_config_txn_t *transaction;
    const char *value;
    CHECK(cog_config_begin(tree, &transaction) == COG_OK);
    CHECK(cog_config_get(transaction, "prompts.old.file", &value) == COG_ERROR_NOT_FOUND);
    cog_config_tree_free(tree);

    char text[120];
    size_t length;
    CHECK(cog_settings_read_prompt(directory, "note.md", text, sizeof(text), &length) == COG_OK);
    CHECK(length == strlen(text) && !strcmp(text, "# A prompt\n\nUse a concise response.\n"));
    CHECK(cog_settings_read_prompt(directory, "note.md", text, 4, &length) == COG_ERROR_LIMIT);
    CHECK(cog_settings_read_prompt(directory, "../note.md", text, sizeof(text), &length) != COG_OK);
    CHECK(cog_settings_read_prompt(directory, "settings.json", text, sizeof(text), &length) != COG_OK);
    CHECK(cog_settings_read_prompt(directory, "settings.conf", text, sizeof(text), &length) != COG_OK);
    char symlink_path[512];
    CHECK(snprintf(symlink_path, sizeof(symlink_path), "%s/link.md", directory) > 0);
    CHECK(symlink("note.md", symlink_path) == 0);
    CHECK(cog_settings_read_prompt(directory, "link.md", text, sizeof(text), &length) != COG_OK);
    remove_file(directory, "link.md");
    remove_file(directory, "note.md");
    remove_file(directory, "settings.conf");
}

int main(void)
{
    char directory[] = "settings-v1-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    exercise_editor(directory);
    exercise_files(directory);
    remove_file(directory, "settings.json");
    remove_file(directory, ".settings.lock");
    CHECK(rmdir(directory) == 0);
    return EXIT_SUCCESS;
}
