/*
  concat_fst: concatenate fst files row-wise into one ordinary (format 1) fst file by copying
  the compressed column blocks, without decompressing or recompressing them.

  Requirements (checked):
  - every input is an ordinary fst file (format 1: written by write_fst, no appended segments)
    without keys;
  - all inputs have the same column names, types, attributes and scales; factor columns have
    identical level dictionaries; annotations (e.g. time zones) are identical;
  - column types: integer, double, integer64, factor (logical, character, byte and byte-block
    columns are refused: they use variable-size or fixed-ratio blocks);
  - every input except the last non-empty one has a row count that is a multiple of the block
    size of each compressed column (4096 rows covers integer, factor and double columns), so
    the block grid of the output is the concatenation of the input grids.

  The output is a standard format 1 file that every fst reader (CRAN fst included) reads.
*/

#include <Rcpp.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <memory>
#include <stdexcept>
#include <algorithm>

namespace {

// ---- XXH64 (the hash fst uses for its headers; seed FST_HASH_SEED) -----------------------

const uint64_t P1 = 11400714785074694791ULL, P2 = 14029467366897019727ULL,
  P3 = 1609587929392839161ULL, P4 = 9650029242287828579ULL, P5 = 2870177450012600261ULL;

inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
inline uint64_t rd64(const unsigned char* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t rd32(const unsigned char* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t round1(uint64_t acc, uint64_t in) { acc += in * P2; acc = rotl(acc, 31); return acc * P1; }
inline uint64_t merge1(uint64_t acc, uint64_t v) { acc ^= round1(0, v); return acc * P1 + P4; }

uint64_t xxh64(const void* input, size_t len, uint64_t seed) {
  const unsigned char* p = static_cast<const unsigned char*>(input);
  const unsigned char* end = p + len;
  uint64_t h;
  if (len >= 32) {
    const unsigned char* limit = end - 32;
    uint64_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
    do {
      v1 = round1(v1, rd64(p)); p += 8; v2 = round1(v2, rd64(p)); p += 8;
      v3 = round1(v3, rd64(p)); p += 8; v4 = round1(v4, rd64(p)); p += 8;
    } while (p <= limit);
    h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
    h = merge1(h, v1); h = merge1(h, v2); h = merge1(h, v3); h = merge1(h, v4);
  } else {
    h = seed + P5;
  }
  h += static_cast<uint64_t>(len);
  while (p + 8 <= end) { h ^= round1(0, rd64(p)); h = rotl(h, 27) * P1 + P4; p += 8; }
  if (p + 4 <= end) { h ^= static_cast<uint64_t>(rd32(p)) * P1; h = rotl(h, 23) * P2 + P3; p += 4; }
  while (p < end) { h ^= (*p) * P5; h = rotl(h, 11) * P1; ++p; }
  h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
  return h;
}

// ---- fst format constants (fstcore/src/fstlib/interface/fstdefines.h) -------------------

const uint64_t HASH_SEED = 912824571ULL;
const int32_t MAGIC = 0x50414150;
const uint64_t TABLE_META = 48, CHUNKSET_HDR = 80, COLNAMES_HDR = 24, CHUNK_INDEX = 96, DATA_INDEX = 24;
const uint64_t POS_MASK = 0x0000ffffffffffffULL, ALGO_MASK = 0xffff000000000000ULL;
const uint32_t HEADER_SIZE_FACTOR = 16;

struct File {
  std::FILE* f = nullptr;
  std::string path;
  explicit File(const std::string& p, const char* mode) : path(p) {
    f = std::fopen(p.c_str(), mode);
    if (!f) throw std::runtime_error("cannot open '" + p + "'");
    std::setvbuf(f, nullptr, _IOFBF, 1 << 22);
  }
  ~File() { if (f) std::fclose(f); }
  void seek(uint64_t pos) {
    if (fseeko(f, static_cast<off_t>(pos), SEEK_SET) != 0) throw std::runtime_error("seek failed in '" + path + "'");
  }
  uint64_t tell() { return static_cast<uint64_t>(ftello(f)); }
  void read(void* buf, uint64_t n) {
    if (n && std::fread(buf, 1, n, f) != n) throw std::runtime_error("'" + path + "' is truncated or damaged");
  }
  void write(const void* buf, uint64_t n) {
    if (n && std::fwrite(buf, 1, n, f) != n) throw std::runtime_error("write failed for '" + path + "' (disk full?)");
  }
  std::vector<unsigned char> bytes(uint64_t pos, uint64_t n) {
    std::vector<unsigned char> v(n); seek(pos); read(v.data(), n); return v;
  }
};

template <typename T> T get(const std::vector<unsigned char>& b, uint64_t off) {
  T v; std::memcpy(&v, b.data() + off, sizeof(T)); return v;
}
template <typename T> void put(std::vector<unsigned char>& b, uint64_t off, T v) {
  std::memcpy(b.data() + off, &v, sizeof(T));
}

struct Input {
  std::string path;
  uint64_t n_rows = 0;
  int n_cols = 0;
  uint64_t index_pos = 0;                 // start of the chunk index (node D)
  std::vector<unsigned char> prefix;      // bytes [0, end of data chunk header)
  std::vector<uint64_t> col_pos;
  std::vector<uint16_t> col_types;
};

Input parse(const std::string& path) {
  Input in; in.path = path;
  File f(path, "rb");
  std::vector<unsigned char> meta = f.bytes(0, TABLE_META);
  if (get<int32_t>(meta, 44) != MAGIC || get<uint64_t>(meta, 0) != xxh64(meta.data() + 8, TABLE_META - 8, HASH_SEED))
    throw std::runtime_error("'" + path + "' is not an fst file");
  if (get<uint32_t>(meta, 24) != 1)
    throw std::runtime_error("'" + path + "' is not an ordinary (format 1) fst file; files with appended rows or columns are not supported");
  if (get<int32_t>(meta, 40) != 0)
    throw std::runtime_error("'" + path + "' has key columns; write the inputs without keys");
  in.n_cols = get<int32_t>(meta, 28);
  if (in.n_cols <= 0) throw std::runtime_error("'" + path + "' has no columns");
  const uint64_t nc = static_cast<uint64_t>(in.n_cols);
  if (get<uint64_t>(meta, 32) != TABLE_META) throw std::runtime_error("unexpected header layout in '" + path + "'");
  const uint64_t cs_size = CHUNKSET_HDR + 8 * nc;
  std::vector<unsigned char> cs = f.bytes(TABLE_META, cs_size + COLNAMES_HDR);
  if (get<uint64_t>(cs, 0) != xxh64(cs.data() + 8, cs_size - 8, HASH_SEED))
    throw std::runtime_error("damaged chunkset header in '" + path + "'");
  if (get<uint64_t>(cs, 40) != 0) throw std::runtime_error("'" + path + "' has more than one chunkset");
  in.n_rows = get<uint64_t>(cs, 64);
  in.col_types.resize(nc);
  for (uint64_t c = 0; c < nc; ++c) in.col_types[c] = get<uint16_t>(cs, CHUNKSET_HDR + 2 * nc + 2 * c);
  // column names: uncompressed character vector, (n - 1) / 2047 + 1 blocks
  const uint64_t names_pos = TABLE_META + cs_size + COLNAMES_HDR;
  std::vector<unsigned char> ch = f.bytes(names_pos, 8);
  const uint32_t block_chars = get<uint32_t>(ch, 4);
  if ((get<uint32_t>(ch, 0) & 1) != 0 || block_chars == 0) throw std::runtime_error("unexpected column name block in '" + path + "'");
  const uint64_t last_block = (nc - 1) / block_chars;
  std::vector<unsigned char> end_b = f.bytes(names_pos + 8 + 8 * last_block, 8);
  in.index_pos = names_pos + get<uint64_t>(end_b, 0);
  const uint64_t idx_size = CHUNK_INDEX + DATA_INDEX + 8 * nc;
  std::vector<unsigned char> idx = f.bytes(in.index_pos, idx_size);
  if (get<uint64_t>(idx, 0) != xxh64(idx.data() + 8, CHUNK_INDEX - 8, HASH_SEED) ||
      get<uint64_t>(idx, CHUNK_INDEX) != xxh64(idx.data() + CHUNK_INDEX + 8, idx_size - CHUNK_INDEX - 8, HASH_SEED))
    throw std::runtime_error("damaged chunk index in '" + path + "'");
  if (get<uint64_t>(idx, 64) != in.n_rows) throw std::runtime_error("row counts disagree in '" + path + "'");
  in.col_pos.resize(nc);
  for (uint64_t c = 0; c < nc; ++c) in.col_pos[c] = get<uint64_t>(idx, CHUNK_INDEX + DATA_INDEX + 8 * c);
  in.prefix = f.bytes(0, in.index_pos + idx_size);
  if (in.col_pos[0] != in.index_pos + idx_size) throw std::runtime_error("unexpected column layout in '" + path + "'");
  return in;
}

// Copy n bytes from src (current position) to dst.
void copy_bytes(File& src, File& dst, uint64_t n, std::vector<char>& buf) {
  while (n) {
    const uint64_t k = std::min<uint64_t>(n, buf.size());
    src.read(buf.data(), k); dst.write(buf.data(), k); n -= k;
  }
}

int element_size(uint16_t type) {
  switch (type) {
    case 7: case 8: return 4;   // factor codes, integer
    case 9: case 11: return 8;  // double, integer64
    default: return 0;
  }
}

// One column stream (annotation + block index + blocks) of every input, written to out.
// starts[i]: absolute start of input i's stream; only inputs with rows are passed.
void concat_stream(std::vector<std::unique_ptr<File>>& files, const std::vector<uint64_t>& starts,
                   const std::vector<uint64_t>& rows, int elem, File& out, std::vector<char>& buf,
                   const std::string& col) {
  const size_t k = files.size();
  std::vector<std::vector<unsigned char>> ann(k);
  std::vector<uint64_t> data_pos(k);      // absolute position after the annotation
  std::vector<uint32_t> hdr0(k), hdr1(k);
  for (size_t i = 0; i < k; ++i) {
    File& f = *files[i];
    f.seek(starts[i]);
    unsigned char a4[4]; f.read(a4, 4);
    uint32_t alen; std::memcpy(&alen, a4, 4);
    const uint32_t len = (alen & 0x80000000u) ? (alen & 0x7fffffffu) : 0;
    ann[i].assign(a4, a4 + 4);
    if (len) { std::vector<unsigned char> a(len); f.read(a.data(), len); ann[i].insert(ann[i].end(), a.begin(), a.end()); }
    if (ann[i] != ann[0]) throw std::runtime_error("column '" + col + "' has different annotations (attributes) in the inputs");
    data_pos[i] = starts[i] + 4 + len;
    if (rows[i] > 0) { unsigned char h[8]; f.read(h, 8); std::memcpy(&hdr0[i], h, 4); std::memcpy(&hdr1[i], h + 4, 4); }
  }
  out.write(ann[0].data(), ann[0].size());
  uint64_t total = 0;
  for (size_t i = 0; i < k; ++i) total += rows[i];
  if (total == 0) return;
  const bool compressed = hdr0[0] != 0;
  for (size_t i = 0; i < k; ++i) {
    if ((hdr0[i] != 0) != compressed || (!compressed && hdr1[i] != 0))
      throw std::runtime_error("column '" + col + "' is stored with different or fixed-ratio compression in the inputs "
                               "(write all inputs with the same compress setting, > 0)");
  }
  if (!compressed) {   // raw values: header {0, 0} then the data
    const uint32_t z[2] = {0, 0};
    out.write(z, 8);
    for (size_t i = 0; i < k; ++i) { files[i]->seek(data_pos[i] + 8); copy_bytes(*files[i], out, rows[i] * elem, buf); }
    return;
  }
  const uint32_t block = hdr1[0];
  uint32_t max_comp = 0;
  std::vector<uint64_t> nb(k);
  uint64_t n_blocks = 0;
  for (size_t i = 0; i < k; ++i) {
    if (hdr1[i] != block) throw std::runtime_error("column '" + col + "' has different block sizes in the inputs");
    if (i + 1 < k && rows[i] % block != 0)
      throw std::runtime_error("input " + std::to_string(i + 1) + " ('" + files[i]->path + "') has " + std::to_string(rows[i]) +
                               " rows, not a multiple of the block size " + std::to_string(block) + " of column '" + col +
                               "'; all inputs except the last must be block aligned");
    max_comp = std::max(max_comp, hdr0[i]);
    nb[i] = 1 + (rows[i] - 1) / block;
    n_blocks += nb[i];
  }
  // block index: header (max block size, block size), n_blocks start positions, end position;
  // positions are relative to the stream start (after the annotation), algorithm in the 2 high bytes
  std::vector<uint64_t> index(n_blocks + 1);
  std::vector<uint64_t> src_from(k), src_len(k);
  uint64_t pos = 16 + 8 * n_blocks, b = 0;
  for (size_t i = 0; i < k; ++i) {
    std::vector<uint64_t> p(nb[i] + 1);
    files[i]->seek(data_pos[i] + 8);
    files[i]->read(p.data(), 8 * (nb[i] + 1));
    const uint64_t first = p[0] & POS_MASK, last = p[nb[i]] & POS_MASK;
    if (first != 16 + 8 * nb[i] || last < first) throw std::runtime_error("unexpected block index in column '" + col + "' of '" + files[i]->path + "'");
    for (uint64_t j = 0; j < nb[i]; ++j) index[b++] = (((p[j] & POS_MASK) - first) + pos) | (p[j] & ALGO_MASK);
    src_from[i] = data_pos[i] + first; src_len[i] = last - first;
    pos += last - first;
  }
  index[n_blocks] = pos;
  const uint32_t h[2] = {max_comp, block};
  out.write(h, 8);
  out.write(index.data(), 8 * (n_blocks + 1));
  for (size_t i = 0; i < k; ++i) { files[i]->seek(src_from[i]); copy_bytes(*files[i], out, src_len[i], buf); }
}

}  // namespace

// [[Rcpp::export(rng = false)]]
SEXP fstconcat(Rcpp::CharacterVector paths, Rcpp::String out_path) {
  try {
    const size_t n = paths.size();
    if (n == 0) throw std::runtime_error("no inputs");
    std::vector<Input> in;
    for (size_t i = 0; i < n; ++i) in.push_back(parse(Rcpp::as<std::string>(paths[i])));
    const Input& a = in[0];
    const uint64_t nc = static_cast<uint64_t>(a.n_cols);
    const uint64_t cs_size = CHUNKSET_HDR + 8 * nc;
    const uint64_t names_pos = TABLE_META + cs_size + COLNAMES_HDR;
    for (size_t i = 1; i < n; ++i) {
      const Input& b = in[i];
      if (b.n_cols != a.n_cols) throw std::runtime_error("'" + b.path + "' has a different number of columns");
      // types, attributes, base types, scales and the column names must match byte for byte
      if (!std::equal(a.prefix.begin() + TABLE_META + CHUNKSET_HDR, a.prefix.begin() + TABLE_META + cs_size,
                      b.prefix.begin() + TABLE_META + CHUNKSET_HDR) ||
          a.index_pos != b.index_pos ||
          !std::equal(a.prefix.begin() + names_pos, a.prefix.begin() + a.index_pos, b.prefix.begin() + names_pos))
        throw std::runtime_error("'" + b.path + "' has different column names or types than '" + a.path + "'");
    }
    for (uint64_t c = 0; c < nc; ++c) {
      const uint16_t t = a.col_types[c];
      if (element_size(t) == 0)
        throw std::runtime_error("column " + std::to_string(c + 1) + " has type " + std::to_string(t) +
                                 "; concat_fst supports integer, double, integer64 and factor columns");
    }
    // inputs with rows (empty inputs contribute nothing)
    std::vector<size_t> use;
    uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) if (in[i].n_rows > 0) { use.push_back(i); total += in[i].n_rows; }
    if (use.empty()) use.push_back(0);

    std::vector<std::unique_ptr<File>> files;
    std::vector<uint64_t> rows;
    for (size_t i : use) { files.emplace_back(new File(in[i].path, "rb")); rows.push_back(in[i].n_rows); }
    File out(out_path, "wb");
    std::vector<unsigned char> prefix = a.prefix;
    out.write(prefix.data(), prefix.size());
    std::vector<uint64_t> col_out(nc);
    std::vector<char> buf(1 << 24);
    for (uint64_t c = 0; c < nc; ++c) {
      const std::string col = std::to_string(c + 1);
      col_out[c] = out.tell();
      std::vector<uint64_t> starts(use.size());
      if (a.col_types[c] == 7) {   // factor: header, levels, then the code stream at levelVecPos
        std::vector<unsigned char> levels0;
        for (size_t j = 0; j < use.size(); ++j) {
          const Input& b = in[use[j]];
          std::vector<unsigned char> h = files[j]->bytes(b.col_pos[c], HEADER_SIZE_FACTOR);
          const uint32_t n_levels = get<uint32_t>(h, 4);
          const uint64_t code_pos = get<uint64_t>(h, 8);
          if (n_levels == 0) throw std::runtime_error("factor column " + col + " without levels is not supported");
          if (code_pos < b.col_pos[c] + HEADER_SIZE_FACTOR) throw std::runtime_error("damaged factor column " + col + " in '" + b.path + "'");
          std::vector<unsigned char> lv = files[j]->bytes(b.col_pos[c] + HEADER_SIZE_FACTOR, code_pos - b.col_pos[c] - HEADER_SIZE_FACTOR);
          if (j == 0) {
            levels0 = lv;
            put<uint64_t>(h, 8, col_out[c] + HEADER_SIZE_FACTOR + lv.size());
            out.write(h.data(), h.size());
            out.write(lv.data(), lv.size());
          } else if (lv != levels0) {
            throw std::runtime_error("factor column " + col + " has different levels in '" + b.path + "' than in '" + in[use[0]].path + "'");
          }
          starts[j] = code_pos;
        }
      } else {
        for (size_t j = 0; j < use.size(); ++j) starts[j] = in[use[j]].col_pos[c];
      }
      concat_stream(files, starts, rows, element_size(a.col_types[c]), out, buf, col);
    }
    // header: row counts, column positions, hashes
    put<uint64_t>(prefix, TABLE_META + 64, total);
    put<uint64_t>(prefix, TABLE_META, xxh64(prefix.data() + TABLE_META + 8, cs_size - 8, HASH_SEED));
    const uint64_t ix = a.index_pos;
    put<uint64_t>(prefix, ix + 64, total);
    put<uint64_t>(prefix, ix, xxh64(prefix.data() + ix + 8, CHUNK_INDEX - 8, HASH_SEED));
    for (uint64_t c = 0; c < nc; ++c) put<uint64_t>(prefix, ix + CHUNK_INDEX + DATA_INDEX + 8 * c, col_out[c]);
    put<uint64_t>(prefix, ix + CHUNK_INDEX,
                  xxh64(prefix.data() + ix + CHUNK_INDEX + 8, DATA_INDEX + 8 * nc - 8, HASH_SEED));
    out.seek(0);
    out.write(prefix.data(), prefix.size());
    if (std::fflush(out.f) != 0) throw std::runtime_error("write failed for '" + out.path + "' (disk full?)");
    return Rcpp::wrap(static_cast<double>(total));
  } catch (const std::exception& e) {
    Rcpp::stop(std::string("concat_fst: ") + e.what());
  }
  return R_NilValue;
}
