#include "ntuple_test.hxx"

#ifdef R__HAS_SPECTRA8
#include "ZipSpectra8.h"

#include <cstdint>
#include <cstring>
#include <vector>
#endif

TEST(RNTupleZip, Basics)
{
   std::string data = "xxxxxxxxxxxxxxxxxxxxxxxx";
   auto zipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.length(), 101, zipBuffer.get());
   EXPECT_LT(szZipped, data.length());
   auto unzipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.length(), unzipBuffer.get());
   EXPECT_EQ(data, std::string_view(unzipBuffer.get(), data.length()));
}

TEST(RNTupleZip, Empty)
{
   char x = 0;
   char z;
   EXPECT_EQ(0U, RNTupleCompressor::Zip(&x, 0, 0, &z));
   EXPECT_EQ(0U, RNTupleCompressor::Zip(&x, 0, 101, &z));

   // Don't crash
   RNTupleDecompressor::Unzip(&x, 0, 0, &x);
}

TEST(RNTupleZip, Uncompressed)
{
   char X = 'x';
   char Z;
   EXPECT_EQ(1U, RNTupleCompressor::Zip(&X, 1, 0, &Z));
   RNTupleDecompressor::Unzip(&Z, 1, 1, &X);
   EXPECT_EQ('x', X);
}

TEST(RNTupleZip, Small)
{
   char X = 'x';
   char Z;
   EXPECT_EQ(1U, RNTupleCompressor::Zip(&X, 1, 101, &Z));
   RNTupleDecompressor::Unzip(&Z, 1, 1, &X);
   EXPECT_EQ('x', X);
}

TEST(RNTupleZip, LargeWithOutputBuffer)
{
   constexpr unsigned int N = kMAXZIPBUF + 32;
   auto zipBuffer = MakeUninitArray<unsigned char>(N);
   auto unzipBuffer = MakeUninitArray<char>(N);
   std::string data(N, 'x');

   /// One byte more than a block: two blocks of about the same size, both compressed (no 1-byte trailing block,
   /// which could not be compressed and would leave the entire buffer uncompressed)
   auto szZip = RNTupleCompressor::Zip(data.data(), kMAXZIPBUF + 1, 101, zipBuffer.get());
   EXPECT_LT(szZip, static_cast<unsigned int>(kMAXZIPBUF) + 1);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZip, kMAXZIPBUF + 1, unzipBuffer.get());
   EXPECT_EQ(std::string_view(data.data(), kMAXZIPBUF + 1), std::string_view(unzipBuffer.get(), kMAXZIPBUF + 1));

   szZip = RNTupleCompressor::Zip(data.data(), data.length(), 101, zipBuffer.get());
   EXPECT_LT(szZip, N);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZip, N, unzipBuffer.get());
   EXPECT_EQ(data, std::string_view(unzipBuffer.get(), N));
}

TEST(RNTupleZip, LargeJustAboveBlocks)
{
   // Buffers just above one or two blocks: a page of 2^24 or 2^25 bytes must not be stored uncompressed
   for (std::size_t n : {std::size_t(kMAXZIPBUF) + 1, std::size_t(kMAXZIPBUF) + 2, std::size_t(1) << 25}) {
      auto zipBuffer = MakeUninitArray<unsigned char>(n);
      auto unzipBuffer = MakeUninitArray<char>(n);
      std::string data(n, 'x');
      for (int compression : {101, 207, 404, 505}) {
         auto szZip = RNTupleCompressor::Zip(data.data(), n, compression, zipBuffer.get());
         EXPECT_LT(szZip, n) << "size " << n << ", compression " << compression;
         RNTupleDecompressor::Unzip(zipBuffer.get(), szZip, n, unzipBuffer.get());
         EXPECT_EQ(data, std::string_view(unzipBuffer.get(), n));
      }
   }
}

TEST(RNTupleZip, CorruptedInput)
{
   std::string data = "xxxxxxxxxxxxxxxxxxxxxxxx";
   auto zipBuffer = MakeUninitArray<unsigned char>(data.length());
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.length(), 101, zipBuffer.get());
   EXPECT_LT(szZipped, data.length());
   auto unzipBuffer = MakeUninitArray<unsigned char>(data.length());
   // corrupt the buffer header
   memset(zipBuffer.get() + 1, 0xCD, 5);
   EXPECT_THROW(RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.length(), unzipBuffer.get()),
                ROOT::RException);
}

#ifdef R__HAS_SPECTRA8
TEST(RNTupleZip, Spectra8)
{
   std::string data = "xxxxxxxxxxxxxxxxxxxxxxxx";
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8,
                                                     ROOT::RCompressionSetting::ELevel::kDefaultSpectra8);
   auto zipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.length(), compression, zipBuffer.get());
   EXPECT_LT(szZipped, data.length());
   auto unzipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.length(), unzipBuffer.get());
   EXPECT_EQ(data, std::string_view(unzipBuffer.get(), data.length()));
}

TEST(RNTupleZip, Spectra8Filters)
{
   R__SetSpectra8Filters(1);
   R__SetSpectra8Bwt(0);
   std::vector<std::uint32_t> column(1024);
   for (std::size_t i = 0; i < column.size(); ++i)
      column[i] = static_cast<std::uint32_t>(i);
   const auto *data = reinterpret_cast<const char *>(column.data());
   const auto dataLen = column.size() * sizeof(std::uint32_t);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 6);
   auto zipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   auto szZipped = RNTupleCompressor::Zip(data, dataLen, compression, zipBuffer.get());
   EXPECT_LT(szZipped, dataLen);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, dataLen, unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data, unzipBuffer.get(), dataLen));
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8Bwt)
{
   R__SetSpectra8Filters(0);
   R__SetSpectra8Codec(kSpectra8CodecBwt);
   std::string data(4096, 'a');
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 6);
   auto zipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.length(), compression, zipBuffer.get());
   EXPECT_LT(szZipped, data.length());
   auto unzipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.length(), unzipBuffer.get());
   EXPECT_EQ(data, std::string_view(unzipBuffer.get(), data.length()));
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8FilterOptions)
{
   R__SetSpectra8Codec(kSpectra8CodecBeam);
   R__SetSpectra8Filters(1);
   R__SetSpectra8FilterFallback(0);
   R__SetSpectra8FilterRle(1);
   R__SetSpectra8FilterDict(0);
   std::vector<std::uint32_t> column(1024);
   for (std::size_t i = 0; i < column.size(); ++i)
      column[i] = static_cast<std::uint32_t>(i);
   const auto *data = reinterpret_cast<const char *>(column.data());
   const auto dataLen = column.size() * sizeof(std::uint32_t);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 6);
   auto zipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   auto szZipped = RNTupleCompressor::Zip(data, dataLen, compression, zipBuffer.get());
   EXPECT_LT(szZipped, dataLen);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, dataLen, unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data, unzipBuffer.get(), dataLen));
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
   R__SetSpectra8FilterFallback(1);
   R__SetSpectra8FilterDict(1);
}

TEST(RNTupleZip, Spectra8ExternalCodec)
{
   if (!R__Spectra8CodecAvailable(kSpectra8CodecZstd))
      GTEST_SKIP() << "spectra8 zstd backend not available";

   R__SetSpectra8Codec(kSpectra8CodecZstd);
   R__SetSpectra8Filters(0);
   std::string data(4096, 'x');
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 6);
   auto zipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.length(), compression, zipBuffer.get());
   EXPECT_LT(szZipped, data.length());
   auto unzipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.length(), unzipBuffer.get());
   EXPECT_EQ(data, std::string_view(unzipBuffer.get(), data.length()));
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8NativeCodecs)
{
   const int codecs[] = {kSpectra8CodecMosaic, kSpectra8CodecCrystal, kSpectra8CodecOracle,
                         kSpectra8CodecFlash,  kSpectra8CodecLaser,   kSpectra8CodecGrating};
   std::string data(4096, 'x');
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   for (int codec : codecs) {
      ASSERT_TRUE(R__Spectra8CodecAvailable(codec));
      R__SetSpectra8Codec(codec);
      R__SetSpectra8Filters(1);
      auto zipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
      auto szZipped = RNTupleCompressor::Zip(data.data(), data.length(), compression, zipBuffer.get());
      EXPECT_LT(szZipped, data.length()) << "codec " << codec;
      auto unzipBuffer = std::unique_ptr<char[]>(new char[data.length()]);
      RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.length(), unzipBuffer.get());
      EXPECT_EQ(data, std::string_view(unzipBuffer.get(), data.length())) << "codec " << codec;
   }
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8Auto)
{
   R__SetSpectra8Codec(kSpectra8CodecAuto);
   R__SetSpectra8AutoMinGainPct(1);
   R__SetSpectra8Filters(1);
   std::vector<std::uint32_t> column(1024);
   for (std::size_t i = 0; i < column.size(); ++i)
      column[i] = static_cast<std::uint32_t>(i);
   const auto *data = reinterpret_cast<const char *>(column.data());
   const auto dataLen = column.size() * sizeof(std::uint32_t);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   auto zipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   auto szZipped = RNTupleCompressor::Zip(data, dataLen, compression, zipBuffer.get());
   EXPECT_LT(szZipped, dataLen);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, dataLen, unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data, unzipBuffer.get(), dataLen));
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8AutoMaxLevel)
{
   R__SetSpectra8Codec(kSpectra8CodecAuto);
   R__SetSpectra8AutoMinGainPct(1);
   R__SetSpectra8AutoMaxLevel(1);
   R__SetSpectra8Filters(1);
   std::vector<std::uint32_t> column(1024);
   for (std::size_t i = 0; i < column.size(); ++i)
      column[i] = static_cast<std::uint32_t>(i);
   const auto *data = reinterpret_cast<const char *>(column.data());
   const auto dataLen = column.size() * sizeof(std::uint32_t);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   auto zipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   auto szZipped = RNTupleCompressor::Zip(data, dataLen, compression, zipBuffer.get());
   EXPECT_LT(szZipped, dataLen);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, dataLen, unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data, unzipBuffer.get(), dataLen));
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8AutoMaxLevel(0);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8AutoCodecs)
{
   EXPECT_EQ(kSpectra8AutoCodecsRoot, R__GetSpectra8AutoCodecs());

   R__SetSpectra8Codec(kSpectra8CodecAuto);
   R__SetSpectra8AutoMinGainPct(0);
   R__SetSpectra8AutoCodecs(kSpectra8CodecBit(kSpectra8CodecBeam));
   R__SetSpectra8Filters(1);
   R__ResetSpectra8CompressStats();

   std::vector<std::uint32_t> column(1024);
   for (std::size_t i = 0; i < column.size(); ++i)
      column[i] = static_cast<std::uint32_t>(i);
   const auto *data = reinterpret_cast<const char *>(column.data());
   const auto dataLen = column.size() * sizeof(std::uint32_t);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   auto zipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   auto szZipped = RNTupleCompressor::Zip(data, dataLen, compression, zipBuffer.get());
   EXPECT_LT(szZipped, dataLen);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, dataLen, unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data, unzipBuffer.get(), dataLen));

   R__Spectra8AutoCodecStatsSummary stats{};
   R__GetSpectra8AutoCodecStatsSummary(&stats);
   EXPECT_GT(stats.auto_selections, 0u);
   EXPECT_EQ(stats.codec_hits[kSpectra8CodecBeam], stats.auto_selections);
   for (int i = 0; i < kSpectra8CodecCount; ++i) {
      if (i != kSpectra8CodecBeam)
         EXPECT_EQ(0u, stats.codec_hits[i]) << "codec " << i;
   }

   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8AutoCodecs(0);
   R__SetSpectra8AutoMinGainPct(1);
   R__SetSpectra8Filters(1);
   EXPECT_EQ(kSpectra8AutoCodecsRoot, R__GetSpectra8AutoCodecs());
}

TEST(RNTupleZip, Spectra8Profile)
{
   EXPECT_EQ(kSpectra8ProfileNone, R__GetSpectra8Profile());

   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(0);
   R__SetSpectra8Profile(kSpectra8ProfileIntMonotonic);
   R__SetSpectra8ProfileId(0);

   std::vector<std::uint32_t> column(4096);
   for (std::size_t i = 0; i < column.size(); ++i)
      column[i] = static_cast<std::uint32_t>(i);
   const auto *data = reinterpret_cast<const char *>(column.data());
   const auto dataLen = column.size() * sizeof(std::uint32_t);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   auto zipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   auto szZipped = RNTupleCompressor::Zip(data, dataLen, compression, zipBuffer.get());
   EXPECT_LT(szZipped, dataLen);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[dataLen]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, dataLen, unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data, unzipBuffer.get(), dataLen));

   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
   R__SetSpectra8Profile(kSpectra8ProfileNone);
   R__SetSpectra8ProfileId(0);
   EXPECT_EQ(kSpectra8ProfileNone, R__GetSpectra8Profile());
}

namespace {

/// A 32-bit column with a trend and a little noise, as bytes.
std::vector<char> MakeSpectra8OpenZlColumn(std::size_t nElements)
{
   std::vector<std::uint32_t> column(nElements);
   std::uint32_t x = 12345;
   for (std::size_t i = 0; i < column.size(); ++i) {
      x = x * 1664525u + 1013904223u;
      column[i] = 1000u + static_cast<std::uint32_t>(i) * 3u + (x >> 28);
   }
   std::vector<char> bytes(column.size() * sizeof(std::uint32_t));
   std::memcpy(bytes.data(), column.data(), bytes.size());
   return bytes;
}

} // anonymous namespace

TEST(RNTupleZip, Spectra8OpenZl)
{
   if (!R__Spectra8CodecAvailable(kSpectra8CodecOpenZl))
      GTEST_SKIP() << "spectra8 OpenZL backend not available";

   const auto data = MakeSpectra8OpenZlColumn(16 * 1024);
   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   R__SetSpectra8Codec(kSpectra8CodecOpenZl);
   auto zipBuffer = std::unique_ptr<char[]>(new char[data.size()]);
   auto unzipBuffer = std::unique_ptr<char[]>(new char[data.size()]);

   // The generic graph, with and without the byte filters in front of it
   for (int filters : {0, 1}) {
      R__SetSpectra8Filters(filters);
      auto szZipped = RNTupleCompressor::Zip(data.data(), data.size(), compression, zipBuffer.get());
      EXPECT_LT(szZipped, data.size()) << "filters " << filters;
      std::memset(unzipBuffer.get(), 0, data.size());
      RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.size(), unzipBuffer.get());
      EXPECT_EQ(0, std::memcmp(data.data(), unzipBuffer.get(), data.size())) << "filters " << filters;
   }
   const auto szGeneric = RNTupleCompressor::Zip(data.data(), data.size(), compression, zipBuffer.get());

   // A compressor id that was never registered must not lose the page: it is written with the generic graph.
   R__ResetSpectra8CompressStats();
   R__SetSpectra8CallOpenZlModel(0x7fffff01u);
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.size(), compression, zipBuffer.get());
   EXPECT_EQ(0x7fffff01u, R__GetSpectra8CallOpenZlModel());
   R__SetSpectra8CallOpenZlModel(0);
   EXPECT_EQ(szGeneric, szZipped);
   std::memset(unzipBuffer.get(), 0, data.size());
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.size(), unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data.data(), unzipBuffer.get(), data.size()));
   R__Spectra8CompressStatsSummary stats{};
   R__GetSpectra8CompressStatsSummary(&stats);
   EXPECT_EQ(0u, stats.openzl_model_pages);
   EXPECT_EQ(1u, stats.openzl_model_fallbacks);

   // The id is ignored by every other codec.
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__ResetSpectra8CompressStats();
   R__SetSpectra8CallOpenZlModel(0x7fffff01u);
   szZipped = RNTupleCompressor::Zip(data.data(), data.size(), compression, zipBuffer.get());
   R__SetSpectra8CallOpenZlModel(0);
   EXPECT_LT(szZipped, data.size());
   R__GetSpectra8CompressStatsSummary(&stats);
   EXPECT_EQ(0u, stats.openzl_model_pages);
   EXPECT_EQ(0u, stats.openzl_model_fallbacks);

   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8OpenZlTrainedModel)
{
   if (!R__Spectra8CodecAvailable(kSpectra8CodecOpenZl))
      GTEST_SKIP() << "spectra8 OpenZL backend not available";

   const auto data = MakeSpectra8OpenZlColumn(64 * 1024);
   EXPECT_EQ(0, R__Spectra8OpenZlTrainAndRegister(0x7fffff02u, data.data(), data.size(), 3));
   EXPECT_EQ(0, R__Spectra8OpenZlRegisterModel(0, data.data(), 16));

   std::size_t modelSize = 0;
   if (!R__Spectra8OpenZlTrainModel(data.data(), data.size(), sizeof(std::uint32_t), nullptr, &modelSize))
      GTEST_SKIP() << "OpenZL training not available (no zli on PATH or in SPECTRA8_ZLI)";
   ASSERT_GT(modelSize, 0u);

   const unsigned modelId = 0x7fffff02u;
   ASSERT_EQ(1, R__Spectra8OpenZlTrainAndRegister(modelId, data.data(), data.size(), sizeof(std::uint32_t)));
   std::size_t exportedSize = 0;
   EXPECT_EQ(1, R__Spectra8OpenZlExportModel(modelId, nullptr, &exportedSize));
   EXPECT_GT(exportedSize, 0u);

   const int compression = ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
   R__SetSpectra8Codec(kSpectra8CodecOpenZl);
   R__ResetSpectra8CompressStats();
   R__SetSpectra8CallOpenZlModel(modelId);
   auto zipBuffer = std::unique_ptr<char[]>(new char[data.size()]);
   auto szZipped = RNTupleCompressor::Zip(data.data(), data.size(), compression, zipBuffer.get());
   R__SetSpectra8CallOpenZlModel(0);
   EXPECT_LT(szZipped, data.size());
   R__Spectra8CompressStatsSummary stats{};
   R__GetSpectra8CompressStatsSummary(&stats);
   EXPECT_EQ(1u, stats.openzl_model_pages);
   EXPECT_EQ(0u, stats.openzl_model_fallbacks);

   // The page is an ordinary OpenZL frame: decoding does not look at the compressor.
   auto unzipBuffer = std::unique_ptr<char[]>(new char[data.size()]);
   RNTupleDecompressor::Unzip(zipBuffer.get(), szZipped, data.size(), unzipBuffer.get());
   EXPECT_EQ(0, std::memcmp(data.data(), unzipBuffer.get(), data.size()));

   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   R__SetSpectra8Filters(1);
}

TEST(RNTupleZip, Spectra8OpenZlLearnedWrite)
{
   if (!R__Spectra8CodecAvailable(kSpectra8CodecOpenZl))
      GTEST_SKIP() << "spectra8 OpenZL backend not available";

   // Without the zli trainer, the columns stay on the generic graph and the sink says so once per process.
   ROOT::TestSupport::CheckDiagsRAII diags;
   diags.optionalDiag(kWarning, "[ROOT.NTuple]", "OpenZL training failed", /*matchFullMessage=*/false);

   const auto probe = MakeSpectra8OpenZlColumn(4 * 1024);
   std::size_t probeModelSize = 0;
   const bool canTrain =
      R__Spectra8OpenZlTrainModel(probe.data(), probe.size(), sizeof(std::uint32_t), nullptr, &probeModelSize) != 0;

   FileRaii fileGuard("test_ntuple_zip_spectra8_openzl_learned.root");
   constexpr std::size_t kNEntries = 50000;
   R__SetSpectra8Codec(kSpectra8CodecOpenZl);
   R__SetSpectra8Filters(1);
   R__ResetSpectra8CompressStats();
   {
      auto model = ROOT::RNTupleModel::Create();
      auto pt = model->MakeField<float>("pt");
      auto n = model->MakeField<std::int32_t>("n");
      ROOT::RNTupleWriteOptions options;
      options.SetCompression(ROOT::RCompressionSetting::EAlgorithm::kSpectra8, 5);
      options.SetEnableColumnEncoding(false);
      options.SetEnableLearnedProfiles(true);
      options.SetLearnedProfileSampleSize(16 * 1024);
      auto writer = ROOT::RNTupleWriter::Recreate(std::move(model), "ntpl", fileGuard.GetPath(), options);
      for (std::size_t i = 0; i < kNEntries; ++i) {
         *pt = 20.f + 0.001f * static_cast<float>(i % 1000);
         *n = static_cast<std::int32_t>(i % 37);
         writer->Fill();
      }
   }
   R__Spectra8CompressStatsSummary stats{};
   R__GetSpectra8CompressStatsSummary(&stats);
   R__SetSpectra8Codec(kSpectra8CodecCrystal);
   if (canTrain)
      EXPECT_GT(stats.openzl_model_pages, 0u);
   else
      EXPECT_EQ(0u, stats.openzl_model_pages);

   auto reader = RNTupleReader::Open("ntpl", fileGuard.GetPath());
   ASSERT_EQ(kNEntries, reader->GetNEntries());
   // The trained compressors stay with the writer: no column carries a compression context.
   for (const auto &column : reader->GetDescriptor().GetColumnIterable())
      EXPECT_FALSE(column.GetCompressionContext().has_value());
   auto viewPt = reader->GetView<float>("pt");
   auto viewN = reader->GetView<std::int32_t>("n");
   for (std::size_t i = 0; i < kNEntries; ++i) {
      ASSERT_FLOAT_EQ(20.f + 0.001f * static_cast<float>(i % 1000), viewPt(i)) << "entry " << i;
      ASSERT_EQ(static_cast<std::int32_t>(i % 37), viewN(i)) << "entry " << i;
   }
}
#endif
