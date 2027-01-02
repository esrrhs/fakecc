/* Benchmark workload for cjson: JSON parse, traverse, serialize round-trip. */
package main;

import cjson;
import runtime;

int main(void) {
    /* Build a realistic ~16 KB nested JSON payload programmatically once */
    cjson.cJSON *seed = cjson.cJSON_CreateObject();
    cjson.cJSON_AddStringToObject(seed, "service", "fakecc-benchmark");
    cjson.cJSON_AddNumberToObject(seed, "version", 2027);
    cjson.cJSON *records = cjson.cJSON_AddArrayToObject(seed, "records");
    int i;
    for (i = 0; i < 80; i++) {
        cjson.cJSON *rec = cjson.cJSON_CreateObject();
        cjson.cJSON_AddNumberToObject(rec, "id", (double)(1000 + i));
        cjson.cJSON_AddStringToObject(rec, "name", "item_\"alpha\"\tbeta");
        cjson.cJSON_AddNumberToObject(rec, "score", (double)i * 1.25 - 17.5);
        cjson.cJSON_AddBoolToObject(rec, "active", (i & 1) == 0);
        cjson.cJSON *tags = cjson.cJSON_AddArrayToObject(rec, "tags");
        cjson.cJSON_AddItemToArray(tags, cjson.cJSON_CreateString("compiler"));
        cjson.cJSON_AddItemToArray(tags, cjson.cJSON_CreateString("c99"));
        cjson.cJSON_AddItemToArray(tags, cjson.cJSON_CreateNumber((double)(i * 3)));
        cjson.cJSON *meta = cjson.cJSON_AddObjectToObject(rec, "meta");
        cjson.cJSON_AddNumberToObject(meta, "x", (double)(i % 13));
        cjson.cJSON_AddNumberToObject(meta, "y", (double)(i % 17));
        cjson.cJSON_AddItemToArray(records, rec);
    }
    char *doc = cjson.cJSON_PrintUnformatted(seed);
    cjson.cJSON_Delete(seed);
    if (!doc) return 1;

    unsigned int acc = 0;
    int it;
    for (it = 0; it < 120; it++) {
        cjson.cJSON *root = cjson.cJSON_Parse(doc);
        if (!root) return 2;
        cjson.cJSON *arr = cjson.cJSON_GetObjectItemCaseSensitive(root, "records");
        int n = cjson.cJSON_GetArraySize(arr);
        double total = 0.0;
        for (i = 0; i < n; i++) {
            cjson.cJSON *rec = cjson.cJSON_GetArrayItem(arr, i);
            cjson.cJSON *sc = cjson.cJSON_GetObjectItemCaseSensitive(rec, "score");
            cjson.cJSON *id = cjson.cJSON_GetObjectItemCaseSensitive(rec, "id");
            total += sc->valuedouble + (double)id->valueint;
        }
        char *out = cjson.cJSON_PrintUnformatted(root);
        if (!out) return 3;
        acc = (acc * 131u) ^ (unsigned int)(long long)total ^ (unsigned int)runtime.strlen(out);
        cjson.cJSON_free(out);
        cjson.cJSON_Delete(root);
    }
    cjson.cJSON_free(doc);
    runtime.printf("cjson %u\n", acc);
    return 0;
}
