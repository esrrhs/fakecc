/* cJSON FakeCC port functional tests. */
package main;

import cjson;
import runtime;

static int failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        runtime.printf("FAIL: %s\n", msg);
        failures++;
    }
}

static int test_parse_and_roundtrip(void) {
    const char *sample =
        "{\n"
        "  \"name\": \"fakecc \\\"port\\\"\\nline2\\t\\u0041\",\n"
        "  \"version\": 42,\n"
        "  \"pi\": 3.141592653589793,\n"
        "  \"neg\": -1.25e-4,\n"
        "  \"active\": true,\n"
        "  \"disabled\": false,\n"
        "  \"nothing\": null,\n"
        "  \"tags\": [\"compiler\", \"c99\", \"x86_64\", 1, 2, 3],\n"
        "  \"nested\": {\"a\": [{\"x\": 10, \"y\": -20}, {\"x\": 30, \"y\": 40}], \"utf8\": \"你好世界\"}\n"
        "}";

    cjson.cJSON *root = cjson.cJSON_Parse(sample);
    check(root != 0, "parse valid JSON");
    if (!root) return 1;

    check(cjson.cJSON_IsObject(root), "root is object");
    cjson.cJSON *name = cjson.cJSON_GetObjectItemCaseSensitive(root, "name");
    check(cjson.cJSON_IsString(name), "name is string");
    check(runtime.strcmp(name->valuestring, "fakecc \"port\"\nline2\tA") == 0, "escaped string matches");

    cjson.cJSON *ver = cjson.cJSON_GetObjectItemCaseSensitive(root, "version");
    check(cjson.cJSON_IsNumber(ver) && ver->valueint == 42, "version == 42");

    cjson.cJSON *pi = cjson.cJSON_GetObjectItemCaseSensitive(root, "pi");
    double diff = pi->valuedouble - 3.141592653589793;
    if (diff < 0) diff = -diff;
    check(diff < 1e-12, "pi float accuracy");

    cjson.cJSON *neg = cjson.cJSON_GetObjectItemCaseSensitive(root, "neg");
    double ndiff = neg->valuedouble - (-1.25e-4);
    if (ndiff < 0) ndiff = -ndiff;
    check(ndiff < 1e-12, "neg sci float accuracy");

    check(cjson.cJSON_IsTrue(cjson.cJSON_GetObjectItemCaseSensitive(root, "active")), "active true");
    check(cjson.cJSON_IsFalse(cjson.cJSON_GetObjectItemCaseSensitive(root, "disabled")), "disabled false");
    check(cjson.cJSON_IsNull(cjson.cJSON_GetObjectItemCaseSensitive(root, "nothing")), "nothing null");

    cjson.cJSON *tags = cjson.cJSON_GetObjectItemCaseSensitive(root, "tags");
    check(cjson.cJSON_IsArray(tags) && cjson.cJSON_GetArraySize(tags) == 6, "tags size 6");
    check(runtime.strcmp(cjson.cJSON_GetArrayItem(tags, 0)->valuestring, "compiler") == 0, "tags[0]");
    check(cjson.cJSON_GetArrayItem(tags, 5)->valueint == 3, "tags[5]");

    /* Formatted print -> re-parse -> cJSON_Compare */
    char *printed = cjson.cJSON_Print(root);
    check(printed != 0, "cJSON_Print");
    cjson.cJSON *reparsed = cjson.cJSON_Parse(printed);
    check(reparsed != 0, "reparse formatted");
    check(cjson.cJSON_Compare(root, reparsed, 1) != 0, "formatted roundtrip equal");

    /* Unformatted print -> re-parse -> cJSON_Compare */
    char *compact = cjson.cJSON_PrintUnformatted(root);
    check(compact != 0, "cJSON_PrintUnformatted");
    cjson.cJSON *reparsed2 = cjson.cJSON_Parse(compact);
    check(reparsed2 != 0 && cjson.cJSON_Compare(root, reparsed2, 1) != 0, "compact roundtrip equal");

    cjson.cJSON_free(printed);
    cjson.cJSON_free(compact);
    cjson.cJSON_Delete(reparsed);
    cjson.cJSON_Delete(reparsed2);
    cjson.cJSON_Delete(root);
    return 0;
}

static int test_build_mutate_copy(void) {
    cjson.cJSON *obj = cjson.cJSON_CreateObject();
    check(obj != 0, "CreateObject");
    cjson.cJSON_AddStringToObject(obj, "hello", "world");
    cjson.cJSON_AddNumberToObject(obj, "count", 7);
    cjson.cJSON_AddBoolToObject(obj, "ok", 1);
    cjson.cJSON *arr = cjson.cJSON_AddArrayToObject(obj, "items");
    int i;
    for (i = 0; i < 10; i++) {
        cjson.cJSON_AddItemToArray(arr, cjson.cJSON_CreateNumber((double)(i * i)));
    }

    cjson.cJSON *dup = cjson.cJSON_Duplicate(obj, 1);
    check(dup != 0 && cjson.cJSON_Compare(obj, dup, 1) != 0, "deep duplicate equal");

    cjson.cJSON_ReplaceItemInObjectCaseSensitive(dup, "count", cjson.cJSON_CreateNumber(99));
    check(cjson.cJSON_Compare(obj, dup, 1) == 0, "mutated dup differs");
    check(cjson.cJSON_GetObjectItemCaseSensitive(dup, "count")->valueint == 99, "replaced value == 99");

    cjson.cJSON *dup_arr = cjson.cJSON_GetObjectItemCaseSensitive(dup, "items");
    cjson.cJSON_DeleteItemFromArray(dup_arr, 0);
    check(cjson.cJSON_GetArraySize(dup_arr) == 9, "array size after delete == 9");
    check(cjson.cJSON_GetArrayItem(dup_arr, 0)->valueint == 1, "array[0] after delete == 1");

    cjson.cJSON_Delete(dup);
    cjson.cJSON_Delete(obj);
    return 0;
}

static int test_invalid_inputs(void) {
    check(cjson.cJSON_Parse("{invalid}") == 0, "reject {invalid}");
    check(cjson.cJSON_Parse("[1, 2,") == 0, "reject truncated array");
    check(cjson.cJSON_Parse("\"unterminated") == 0, "reject unterminated string");
    return 0;
}

int main(void) {
    test_parse_and_roundtrip();
    test_build_mutate_copy();
    test_invalid_inputs();
    if (failures == 0) {
        runtime.printf("cjson: all tests passed\n");
        return 0;
    }
    runtime.printf("cjson: %d failure(s)\n", failures);
    return 1;
}
