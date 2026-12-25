jpegbench: jpegbench.cpp jpeg.hpp analyze.hpp seq.hpp huff.hpp romp.hpp pdf.hpp
	g++ -std=c++23 -O3 -march=native -Wall -fopenmp $< -o $@ -ljpeg -lcrypto -pthread
jxlserve: jxlserve.cpp
	g++ -std=c++17 -O3 -pthread $< -o $@ -ljxl -ljxl_threads -lcrypto
pjgserve: pjgserve.cpp
	g++ -std=c++17 -O3 -pthread -I $(PACKJPG) $< $(PACKJPG)/packJPGlib.a -o $@ -lcrypto
clean:
	rm -f jpegbench jxlserve pjgserve
