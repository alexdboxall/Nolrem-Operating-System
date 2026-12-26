
export TARGET=x86_64-elf
export PREFIX="/Users/alex/Desktop/TOS/toolchain/output"
export PATH="$PREFIX/bin:$PATH"

cd build
rm -rf binutils || true
rm -rf gcc || true  
mkdir binutils || true
mkdir gcc || true 
cd binutils
../../source/binutils-with-gold-2.46/configure --target=$TARGET --enable-gold --enable-plugins --enable-ld=default --prefix="$PREFIX" --with-sysroot --disable-nls --disable-werror --with-zstd=no
make -j6
make install 
cd ../gcc
../../source/gcc-16.2.0/configure --target=$TARGET --prefix="$PREFIX" --disable-nls --enable-languages=c,c++ --disable-werror --without-headers 
make all-gcc -j6
make all-target-libgcc -j6
make install-gcc
make install-target-libgcc
