// expect_error
package main;

class Value {
public:
    virtual int value() = 0;
};

class Missing {
public:
    int other() { return 1; }
};

int main() {
    Missing missing;
    Value *value = &missing;
    return 0;
}
