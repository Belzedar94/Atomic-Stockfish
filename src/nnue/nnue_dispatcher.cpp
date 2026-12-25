/*
  Atomic-Stockfish, a specialized Atomic Chess engine derived from Stockfish
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Atomic-Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "nnue_dispatcher.h"

#include <fstream>
#include <istream>
#include <sstream>
#include <streambuf>
#include <string>
#include <vector>

#include "../misc.h"

namespace Stockfish::Eval::NNUE {

namespace fs = std::filesystem;

namespace {

fs::path requested_path(fs::path path) {
    if (path.empty())
        path = EvalFile::defaultName;
    return path;
}

void report_incompatible(const std::function<void(std::string_view)>& onVerify,
                         const fs::path&                              path) {
    if (!onVerify)
        return;

    const std::string message =
      "ERROR: Use NNUE is enabled, but a compatible Legacy Atomic V1, AtomicNNUEV2 or Atomic "
      "SFNNv20 network is not available.\n"
      "ERROR: The network file "
      + path.string()
      + " was not loaded successfully.\n"
        "ERROR: The UCI option EvalFile might need to specify the full path, including the "
        "directory name, to the network file.\n"
        "ERROR: Search was not started; the engine remains available.\n";
    onVerify(message);
}

std::vector<fs::path> requested_candidates(const fs::path& rootDirectory,
                                           const fs::path& evalfilePath) {
    std::vector<fs::path> candidates;
    if (evalfilePath.empty())
        return candidates;

    if (evalfilePath.is_absolute())
        candidates.push_back(evalfilePath);
    else
    {
        candidates.push_back(evalfilePath);
        const fs::path rooted = rootDirectory / evalfilePath;
        if (rooted.lexically_normal() != evalfilePath.lexically_normal())
            candidates.push_back(rooted);
    }
    return candidates;
}

// Reads a file already in memory without copying it.
class MemoryStream: private std::streambuf, public std::istream {
   public:
    explicit MemoryStream(std::string_view file) :
        std::istream(static_cast<std::streambuf*>(this)) {
        char* const begin = const_cast<char*>(file.data());
        setg(begin, begin, begin + file.size());
    }
};

}  // namespace

void AnyNetwork::activate_legacy() noexcept {
    switch (backend_)
    {
    case NetworkBackend::LegacyAtomicV1 :
        storage_.legacy.~Network();
        break;
    case NetworkBackend::AtomicNNUEV2 :
        storage_.atomicV2.~Network();
        break;
    case NetworkBackend::AtomicSFNNv20 :
        storage_.sfnnV20.~Network();
        break;
    }
    ::new (static_cast<void*>(&storage_.legacy)) LegacyAtomicV1::Network{};
    backend_ = NetworkBackend::LegacyAtomicV1;
}

void AnyNetwork::activate_v2() noexcept {
    switch (backend_)
    {
    case NetworkBackend::LegacyAtomicV1 :
        storage_.legacy.~Network();
        break;
    case NetworkBackend::AtomicNNUEV2 :
        storage_.atomicV2.~Network();
        break;
    case NetworkBackend::AtomicSFNNv20 :
        storage_.sfnnV20.~Network();
        break;
    }
    ::new (static_cast<void*>(&storage_.atomicV2)) AtomicV2::Network{};
    backend_ = NetworkBackend::AtomicNNUEV2;
}

void AnyNetwork::activate_sfnn_v20() noexcept {
    switch (backend_)
    {
    case NetworkBackend::LegacyAtomicV1 :
        storage_.legacy.~Network();
        break;
    case NetworkBackend::AtomicNNUEV2 :
        storage_.atomicV2.~Network();
        break;
    case NetworkBackend::AtomicSFNNv20 :
        storage_.sfnnV20.~Network();
        break;
    }
    // Not value-initialized: load() writes every byte that is ever read.
    ::new (static_cast<void*>(&storage_.sfnnV20)) SFNNv20::Network;
    backend_ = NetworkBackend::AtomicSFNNv20;
}

bool AnyNetwork::load(const fs::path& rootDirectory,
                      const fs::path& evalfilePath,
                      EvalFile&       evalFile) {
    const fs::path requested = requested_path(evalfilePath);

    // AtomicNNUEV2 networks are external-only. Preserve the historical path
    // order: probe every supported backend at the requested path before moving
    // on to the binary-root-relative path. Otherwise a rooted V2 could
    // incorrectly shadow a cwd Legacy V1 with the same relative EvalFile name.
    if (!evalfilePath.empty())
    {
        for (const fs::path& candidate : requested_candidates(rootDirectory, evalfilePath))
        {
            // The header alone tells these files apart, so nothing else is tried.
            std::ifstream sfnnStream(candidate, std::ios::binary);
            if (sfnnStream && SFNNv20::Network::probe(sfnnStream))
            {
                std::string description, error;
                activate_sfnn_v20();
                if (storage_.sfnnV20.load(sfnnStream, description, error))
                {
                    evalFile.current        = requested;
                    evalFile.netDescription = std::move(description);
                    return true;
                }
                sync_cout << "info string " << candidate.string() << ": " << error << sync_endl;
                continue;
            }

            activate_v2();
            std::ifstream v2Stream(candidate, std::ios::binary);
            if (v2Stream)
            {
                auto v2 = AtomicV2::load_candidate(v2Stream, storage_.atomicV2);
                if (v2)
                {
                    evalFile.current        = requested;
                    evalFile.netDescription = std::move(v2.description);
                    return true;
                }
            }

            activate_legacy();
            std::ifstream legacyStream(candidate, std::ios::binary);
            EvalFile      legacyFile{std::nullopt, ""};
            if (legacyStream
                && storage_.legacy.load_authenticated(legacyStream, requested, legacyFile))
            {
                evalFile = std::move(legacyFile);
                return true;
            }
        }
    }

    // A build may embed one of these files under the default name, as OpenBench
    // does with the network of a test.
    if (requested == EvalFile::defaultName && SFNNv20::Network::probe(Network::embedded_file()))
    {
        MemoryStream stream(Network::embedded_file());
        std::string  description, error;
        activate_sfnn_v20();
        if (storage_.sfnnV20.load(stream, description, error))
        {
            evalFile.current        = requested;
            evalFile.netDescription = std::move(description);
            return true;
        }
    }

    activate_legacy();
    EvalFile candidateFile{std::nullopt, ""};
    storage_.legacy.load(rootDirectory, evalfilePath, candidateFile);
    if (candidateFile.current != requested)
        return false;

    evalFile = std::move(candidateFile);
    return true;
}

bool AnyNetwork::load_authenticated(std::istream&   stream,
                                    const fs::path& logicalPath,
                                    EvalFile&       evalFile) {
    // Both parsers require the complete stream and are intentionally tried on
    // independent snapshots. This method never reopens logicalPath.
    std::ostringstream captured(std::ios::binary);
    captured << stream.rdbuf();
    if (!stream.eof() && stream.fail())
        return false;
    const std::string bytes = std::move(captured).str();

    std::istringstream sfnnStream(bytes, std::ios::binary);
    if (SFNNv20::Network::probe(sfnnStream))
    {
        std::string description, error;
        activate_sfnn_v20();
        if (!storage_.sfnnV20.load(sfnnStream, description, error))
            return false;
        evalFile.current        = logicalPath;
        evalFile.netDescription = std::move(description);
        return true;
    }

    activate_v2();
    std::istringstream v2Stream(bytes, std::ios::binary);
    auto               v2 = AtomicV2::load_candidate(v2Stream, storage_.atomicV2);
    if (v2)
    {
        evalFile.current        = logicalPath;
        evalFile.netDescription = std::move(v2.description);
        return true;
    }

    activate_legacy();
    std::istringstream legacyStream(bytes, std::ios::binary);
    EvalFile           candidateFile{std::nullopt, ""};
    if (!storage_.legacy.load_authenticated(legacyStream, logicalPath, candidateFile))
        return false;
    evalFile = std::move(candidateFile);
    return true;
}

bool AnyNetwork::save(const EvalFile& evalFile, const std::optional<fs::path>& filename) const {
    if (backend_ == NetworkBackend::LegacyAtomicV1)
        return storage_.legacy.save(evalFile, filename);

    if (!evalFile.current.has_value())
    {
        sync_cout << "Failed to export a net. No network file is currently loaded. "
                     "Please load a network file first."
                  << sync_endl;
        return false;
    }

    if (!filename.has_value() && evalFile.current != evalFile.defaultName)
    {
        sync_cout << "Failed to export a net. A non-embedded net can only be saved if the "
                     "filename is specified"
                  << sync_endl;
        return false;
    }

    const fs::path actualFilename = filename.value_or(evalFile.defaultName);
    std::ofstream  stream(actualFilename, std::ios::binary);
    bool           saved = false;
    if (stream)
        saved = backend_ == NetworkBackend::AtomicSFNNv20
                ? storage_.sfnnV20.save(stream, evalFile.netDescription)
                : storage_.atomicV2.save(stream, evalFile.netDescription);
    stream.flush();
    saved = saved && bool(stream);

    sync_cout << (saved ? "Network saved successfully to " + actualFilename.string()
                        : "Failed to export a net")
              << sync_endl;
    return saved;
}

usize AnyNetwork::get_content_hash() const {
    usize hash = 0;
    hash_combine(hash, static_cast<usize>(backend_));
    switch (backend_)
    {
    case NetworkBackend::LegacyAtomicV1 :
        hash_combine(hash, storage_.legacy.get_content_hash());
        break;
    case NetworkBackend::AtomicNNUEV2 :
        hash_combine(hash, storage_.atomicV2.get_content_hash());
        break;
    case NetworkBackend::AtomicSFNNv20 :
        hash_combine(hash, storage_.sfnnV20.get_content_hash());
        break;
    }
    return hash;
}

bool AnyNetwork::verify(const std::function<void(std::string_view)>& onVerify,
                        const EvalFile&                              evalFile,
                        fs::path                                     evalfilePath) const {
    evalfilePath = requested_path(std::move(evalfilePath));
    if (evalFile.current != evalfilePath)
    {
        report_incompatible(onVerify, evalfilePath);
        return false;
    }

    if (backend_ == NetworkBackend::LegacyAtomicV1)
    {
        auto reportLegacy = [&onVerify](std::string_view message) {
            if (!onVerify)
                return;
            constexpr std::string_view prefix = "NNUE evaluation using ";
            if (message.substr(0, prefix.size()) == prefix)
                onVerify(std::string(prefix) + "Legacy Atomic V1 "
                         + std::string(message.substr(prefix.size())));
            else
                onVerify(message);
        };
        return storage_.legacy.verify(reportLegacy, evalFile, evalfilePath);
    }

    if (backend_ == NetworkBackend::AtomicNNUEV2 && !storage_.atomicV2.initialized())
    {
        report_incompatible(onVerify, evalfilePath);
        return false;
    }

    if (backend_ == NetworkBackend::AtomicSFNNv20)
    {
        if (!storage_.sfnnV20.initialized())
        {
            report_incompatible(onVerify, evalfilePath);
            return false;
        }
        if (onVerify)
            onVerify("NNUE evaluation using Atomic SFNNv20 " + evalfilePath.string() + " "
                     + storage_.sfnnV20.shape());
    }

    if (backend_ == NetworkBackend::AtomicNNUEV2 && onVerify)
    {
        const auto shape = AtomicV2::Network::shape();
        onVerify("NNUE evaluation using AtomicNNUEV2 " + evalfilePath.string() + " ("
                 + std::to_string(sizeof(AtomicV2::Network) / (1024 * 1024)) + "MiB, ("
                 + std::to_string(shape.featureDimensions) + ", "
                 + std::to_string(shape.transformedDimensions) + ", "
                 + std::to_string(shape.fc0Outputs) + ", " + std::to_string(shape.fc1Outputs)
                 + ", 1))");
    }
    return true;
}

}  // namespace Stockfish::Eval::NNUE
