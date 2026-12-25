CXXFLAGS = -std=c++23 -O3 -march=native -Wall -Wextra -pthread

mp3bench: mp3bench.cpp mp3.hpp model.hpp tables.hpp
	$(CXX) $(CXXFLAGS) -o $@ mp3bench.cpp -lcrypto

clean:
	rm -f mp3bench
