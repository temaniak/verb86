from pathlib import Path
import hashlib
import os
import tempfile
import zipfile

root = Path(__file__).resolve().parents[1]
inputs = root / 'roms'
archive = inputs / '480L-v410.zip'
assert hashlib.sha256(archive.read_bytes()).hexdigest() == '149bc5f336c25e45849eb5940ac947b5e699e15ac907b81861ffd2622500f878'
with zipfile.ZipFile(archive) as z:
    images = [z.read(f'480L_ROM{i}') for i in range(1, 5)]
assert list(map(len, images)) == [0x10000, 0x20000, 0x20000, 0x20000]
assert images[3][0x726e:0x7273] == b'V4.10'
assert int.from_bytes(images[1][4:8], 'big') == 0x66eae
# Layout starts at virtual 0x20000. Blank bytes are gaps, not mapped ROM on hardware.
host = bytearray(b'\xff' * 0xa0000)
for addr, image in zip((0x20000, 0x60000, 0x80000, 0xa0000), images):
    off = addr - 0x20000
    host[off:off+len(image)] = image
size = int.from_bytes(images[2][0x9d24:0x9d26], 'big')
assert size == 0xb00


def store_image(path, image):
    if path.exists() and path.read_bytes() == image:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=f'.{path.name}.', delete=False) as handle:
        temporary = handle.name
        try:
            handle.write(image)
            handle.close()
            os.replace(temporary, path)
        finally:
            Path(temporary).unlink(missing_ok=True)


store_image(inputs / 'host-68008-v410.bin', host)
store_image(inputs / 'hsp-z80-v410.bin', images[2][0x9d26:0x9d26+size])
print('V4.10 verified; host image @ 0x20000; Z80 loader 0x0b00 bytes @ 0x0000')
