jpegbench: jpegbench.cpp jpeg.hpp analyze.hpp seq.hpp huff.hpp romp.hpp pdf.hpp
	g++ -std=c++23 -O3 -march=native -Wall -fopenmp $< -o $@ -ljpeg -lcrypto -pthread
clean:
	rm -f jpegbench
