// expect: 0
// A reused comparison must be stored after the ARM64 function creates its frame.
package main;

typedef struct cJSON {
    struct cJSON *next;
    struct cJSON *child;
    int type;
    double valuedouble;
    char *string;
} cJSON;
typedef int cJSON_bool;
static int compare_keys(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
static double absolute(double x) { return x < 0 ? -x : x; }
static cJSON *get_object_item(const cJSON * const object, const char * const name, const cJSON_bool case_sensitive)
{
    cJSON *current_element = 0;
    if ((object == 0) || (name == 0))
        return 0;
    current_element = object->child;
    if (case_sensitive)
    {
        while ((current_element != 0) && (current_element->string != 0) && (compare_keys(name, current_element->string) != 0))
            current_element = current_element->next;
    }
    if ((current_element == 0) || (current_element->string == 0)) {
        return 0;
    }
    return current_element;
}
static cJSON_bool compare_double(double a, double b)
{
    double maxVal = absolute(a) > absolute(b) ? absolute(a) : absolute(b);
    return (absolute(a - b) <= maxVal * 2.22044604925031308084726333618164062e-16);
}
cJSON_bool cJSON_Compare(const cJSON * const a, const cJSON * const b, const cJSON_bool case_sensitive)
{
    if ((a == 0) || (b == 0) || ((a->type & 0xFF) != (b->type & 0xFF)))
        return 0;
    if (a == b)
        return 1;
    switch (a->type & 0xFF)
    {
        case (1 << 3):
            if (compare_double(a->valuedouble, b->valuedouble))
                return 1;
            return 0;
        case (1 << 6):
        {
            cJSON *a_element = 0;
            cJSON *b_element = 0;
            for(a_element = (a != 0) ? (a)->child : 0; a_element != 0; a_element = a_element->next)
            {
                b_element = get_object_item(b, a_element->string, case_sensitive);
                if (b_element == 0)
                    return 0;
                if (!cJSON_Compare(a_element, b_element, case_sensitive))
                    return 0;
            }
            for(b_element = (b != 0) ? (b)->child : 0; b_element != 0; b_element = b_element->next)
            {
                a_element = get_object_item(a, b_element->string, case_sensitive);
                if (a_element == 0)
                    return 0;
                if (!cJSON_Compare(b_element, a_element, case_sensitive))
                    return 0;
            }
            return 1;
        }
        default:
            return 0;
    }
}

int main(void) {
    cJSON x = {0}, y = {0}, a = {0}, b = {0};
    x.type = y.type = 8;
    x.string = y.string = "key";
    x.valuedouble = y.valuedouble = 1.0;
    a.type = b.type = 64;
    a.child = &x;
    b.child = &y;
    return cJSON_Compare(&a, &b, 1) ? 0 : 1;
}
