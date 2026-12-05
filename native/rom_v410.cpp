#include "rom_v410.hpp"

#ifdef _WIN32
#include <juce_cryptography/juce_cryptography.h>
#else
#include <CommonCrypto/CommonDigest.h>
#endif
#include <juce_core/juce_core.h>
#include <algorithm>
#include <span>

namespace lex480::rom {
namespace {

juce::File selectionFile() {
    const auto override = juce::SystemStats::getEnvironmentVariable("LEX480_ROM_SELECTION_FILE", {});
    if (juce::File::isAbsolutePath(override)) return juce::File(override);
#ifdef _WIN32
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getChildFile("Local DSP/480/rom-v410-source.txt");
#else
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getChildFile("Application Support/Local DSP/480/rom-v410-source.txt");
#endif
}

juce::String string(std::string_view value) {
    return juce::String::fromUTF8(value.data(), static_cast<int>(value.size()));
}

bool verify(std::span<const std::uint8_t> bytes, std::string_view sha) {
#ifdef _WIN32
    return juce::SHA256(bytes.data(), bytes.size()).toHexString() == string(sha);
#else
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
    constexpr char hex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < digest.size(); ++i)
        if (sha[2 * i] != hex[digest[i] >> 4] || sha[2 * i + 1] != hex[digest[i] & 15]) return false;
    return true;
#endif
}

bool readChip(juce::InputStream* stream, std::span<std::uint8_t> output, const Chip& chip) {
    return stream && stream->getTotalLength() == static_cast<juce::int64>(chip.size) &&
           stream->read(output.data(), static_cast<int>(output.size())) == static_cast<int>(output.size()) &&
           verify(output, chip.sha256);
}

juce::String chipName(unsigned i) { return "480L_ROM" + juce::String(i + 1); }

} // namespace

std::string selectedPath() {
    const auto file = selectionFile();
    if (file.getSize() <= 0 || file.getSize() > 16384) return {};
    return file.loadFileAsString().toStdString();
}

bool rememberPath(std::string_view path) {
    const auto file = selectionFile();
    if (file.getParentDirectory().createDirectory().failed()) return false;
    juce::TemporaryFile temporary(file);
    if (!temporary.getFile().replaceWithText(string(path), false, false, "\n")) return false;
    return temporary.overwriteTargetFileWithTemporary();
}

std::unique_ptr<Images> read(std::string_view path) {
    if (path.empty() || !juce::File::isAbsolutePath(string(path))) return {};
    const juce::File selected{string(path)};
    const bool directory = selected.isDirectory();
    // A project ROM directory may contain the archive instead of loose chips.
    const auto archiveFile = directory ? selected.getChildFile("480L-v410.zip") : selected;
    const bool useArchive = archiveFile.existsAsFile();
    std::unique_ptr<juce::ZipFile> archive;
    if (useArchive) archive = std::make_unique<juce::ZipFile>(archiveFile);
    if (!archive && !directory) return {};

    auto images = std::make_unique<Images>();
    images->host.fill(0xff);
    for (unsigned i = 0; i < chips.size(); ++i) {
        const auto& chip = chips[i];
        const auto name = chipName(i);
        auto output = std::span(images->host).subspan(chip.address - base, chip.size);
        if (archive) {
            int entryIndex = -1;
            for (int j = 0; j < archive->getNumEntries(); ++j) {
                const auto* entry = archive->getEntry(j);
                const auto leaf = entry->filename.replaceCharacter('\\', '/').fromLastOccurrenceOf("/", false, false);
                if (!leaf.equalsIgnoreCase(name) && !leaf.equalsIgnoreCase(name + ".bin")) continue;
                if (entryIndex != -1) return {};
                entryIndex = j;
            }
            if (entryIndex == -1) return {};
            std::unique_ptr<juce::InputStream> input(archive->createStreamForEntry(entryIndex));
            if (!readChip(input.get(), output, chip)) return {};
        } else {
            auto chipFile = selected.getChildFile(name);
            if (!chipFile.existsAsFile()) chipFile = selected.getChildFile(name + ".bin");
            auto input = chipFile.createInputStream();
            if (!readChip(input.get(), output, chip)) return {};
        }
    }
    std::copy_n(images->host.begin() + (chips[2].address - base) + 0x9d26, z80Size, images->z80.begin());
    return images;
}

} // namespace lex480::rom
