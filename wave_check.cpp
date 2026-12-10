#include <fstream>
#include <iostream>
int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    std::ifstream input(argv[1]);
    int value = 0;
    int count = 0;
    while (input >> value) {
        if (value < 0 || value > 10000) {
            return 2;
        }
        ++count;
    }
    if (!input.eof() || count == 0) {
        return 2;
    }
    std::cout << "samples=" << count << '\n';
}
