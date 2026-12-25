#include "randomizer.h"

// A shuffled play order of the indices [0 .. count-1], walked in sequence.
// Every index comes once per round; a new round is shuffled again.

Randomizer::Randomizer() : currentIndex(0) {
    setCount(0);
}

Randomizer::Randomizer(int _count) : currentIndex(0) {
    setCount(_count);
}

void Randomizer::setCount(int _count) {
    vec.resize(_count > 0 ? _count : 0);
    fill();
    currentIndex = 0;
}

void Randomizer::shuffle() {
    static std::mt19937 rng(std::chrono::steady_clock::now().time_since_epoch().count());
    std::shuffle(vec.begin(), vec.end(), rng);
}

// Start the round at this item: it moves to the front, so all the other
// items follow before anything repeats.
void Randomizer::setCurrent(int _current) {
    int index = indexOf(_current);
    if(index < 0) {
        currentIndex = 0;
        return;
    }
    std::swap(vec[0], vec[index]);
    currentIndex = 0;
}

int Randomizer::indexOf(int item) {
    for(int i = 0; i < static_cast<int>(vec.size()); i++) {
        if(vec[i] == item)
            return i;
    }
    return -1;
}

void Randomizer::fill() {
    for(int i = 0; i < static_cast<int>(vec.size()); i++)
        vec[i] = i;
}

void Randomizer::print() {
    qDebug() << "---vector---";
    for(int item : vec)
        std::cout << item << std::endl;
    qDebug() << "----end----";
}

int Randomizer::next() {
    if(vec.empty())
        return -1;
    if(currentIndex + 1 < static_cast<int>(vec.size())) {
        currentIndex++;
        return vec[currentIndex];
    }
    // round finished: shuffle a new one, not starting with the item just shown
    int last = vec[currentIndex];
    shuffle();
    if(vec.size() > 1 && vec[0] == last)
        std::swap(vec[0], vec[vec.size() - 1]);
    currentIndex = 0;
    return vec[currentIndex];
}

// steps back through the same order (wraps around within the round)
int Randomizer::prev() {
    if(vec.empty())
        return -1;
    if(currentIndex > 0)
        currentIndex--;
    else
        currentIndex = static_cast<int>(vec.size()) - 1;
    return vec[currentIndex];
}
