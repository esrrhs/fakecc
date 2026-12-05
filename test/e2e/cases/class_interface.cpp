// expect: 42
package main;

class Accumulator {
public:
    virtual int add(int n) = 0;
};

class Counter {
private:
    int value;
public:
    int add(int n) {
        this->value = this->value + n;
        return this->value;
    }
};

class Other {
public:
    int add(int n) { return n + 2; }
};

int apply(Accumulator *value) {
    return value->add(20);
}

int main() {
    Counter counter;
    Other other;
    Accumulator *value = &counter;
    int first = apply(value);
    value = &other;
    return first + value->add(20);
}
