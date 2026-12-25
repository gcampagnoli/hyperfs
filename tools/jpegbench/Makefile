jpegbench: jpegbench.cpp jpeg.hpp analyze.hpp seq.hpp huff.hpp romp.hpp pdf.hpp
	g++ -std=c++23 -O3 -march=native -Wall -fopenmp $< -o $@ -ljpeg -lcrypto -pthread
jxlserve: jxlserve.cpp
	g++ -std=c++17 -O3 -pthread $< -o $@ -ljxl -ljxl_threads -lcrypto
pjgserve: pjgserve.cpp
	g++ -std=c++17 -O3 -pthread -I $(PACKJPG) $< $(PACKJPG)/packJPGlib.a -o $@ -lcrypto
DEDUP = -std=c++23 -O3 -march=native -ffp-contract=off -pthread
imdedup: imdedup.cpp common.hpp jpeg.hpp
	g++ $(DEDUP) $< -o $@ -lzstd -lcrypto -ljpeg -lz
wu: wu.cpp common.hpp jpeg.hpp
	g++ $(DEDUP) $< -o $@ -lzstd -lcrypto
lfc: lfc.cpp lf.hpp common.hpp jpeg.hpp
	g++ $(DEDUP) $< -o $@ -lzstd -lcrypto
segni: segni.cpp lf.hpp common.hpp jpeg.hpp
	g++ $(DEDUP) $< -o $@ -lzstd -lcrypto
# Lepton: prima `git clone https://github.com/microsoft/lepton_jpeg_rust` qui e `git -C lepton_jpeg_rust checkout ce95840`
lepserve: lepserve.cpp lepton/src/lib.rs
	cd lepton && RUSTFLAGS="-C target-cpu=native" cargo build --release --ignore-rust-version
	g++ -std=c++17 -O3 -pthread $< lepton/target/release/libleptonshim.a -o $@ -lcrypto -ldl -lm
clean:
	rm -f jpegbench jxlserve pjgserve imdedup wu lfc segni lepserve
