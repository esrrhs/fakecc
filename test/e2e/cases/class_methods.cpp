// expect: 80
package main;

class Counter {
private:
    int value;
    int hidden() { return this->value + 1; }
public:
    int get() { return this->value; }
    int add(int n) {
        this->value = this->value + n;
        return this->value;
    }
};

int main() {
    Counter c;
    return c.add(40) + c.get();
}
