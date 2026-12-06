// expect_error
package main;

class Box {
private:
    int value;
};

int main() {
    Box b;
    return b.value;
}
