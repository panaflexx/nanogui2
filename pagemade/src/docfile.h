/*
 * pagemade/docfile.h — the native file format.
 *
 * A publication is a zip package:
 *   mimetype          "application/vnd.pagemade+zip", first and uncompressed,
 *                     so the file can be recognized without unzipping it
 *   document.json       setup, swatches, assets, stories, pages and items
 *   assets/fonts/...    font programs, when assets are embedded
 *   assets/images/...   picture files, when those are embedded
 *   assets/vectors/...  SVG files, when those are embedded
 *
 * document.json lists the assets the publication uses (fonts, pictures and
 * placed SVGs) by URI (uri.h): an embedded copy is a reference relative to the
 * package root ("assets/fonts/P052-Roman.otf"), a linked one an absolute
 * file: URI. Each entry also keeps "source", the URI the asset came from, so
 * it can be relinked or refreshed. A font loaded from another publication, or
 * a picture with no file of its own, has nothing to link to, so it is always
 * embedded. Picture bytes travel in an ImageStore beside the document; the
 * asset table is what a later library will move between publications.
 *
 * Styles and items write only what differs from the defaults, and reading
 * starts from the defaults, so files from older and newer versions open.
 * Opening also repairs what it can (dangling ids, frames missing from a
 * thread) rather than refusing the file.
 *
 * Saving writes a temporary file next to the target and renames it over the
 * target, so a failed save never damages the previous version.
 */
#pragma once

#include "page.h"
#include "vector.h"

#include <memory>
#include <string>
#include <functional>
#include <vector>

namespace pagemade {

constexpr const char *kPublicationExtension = "pagemade";
constexpr const char *kPublicationMimeType = "application/vnd.pagemade+zip";
constexpr int kFormatVersion = 2;   // 2: picture opacity and borders, compound lines

struct SaveOptions {
    bool embed_assets = false;       // copy fonts and pictures into the file
};

/* A face the publication asked for, found when it was opened. */
struct DocumentFont {
    std::string family, style;
    std::shared_ptr<Font> font;
    bool embedded = false;           // from the package (else a linked file)
};

struct OpenResult {
    bool ok = false;
    std::string error;
    PageDoc doc;
    bool embed_assets = false;       // how the file was saved
    /* Faces to install as document fonts (FontLibrary::add_document_font). */
    std::vector<DocumentFont> fonts;
    /* "Family Style" for faces neither embedded nor installed; the composer
     * falls back to another face. */
    std::vector<std::string> missing_fonts;
    std::vector<std::string> warnings;
    /* Set when document.json was damaged and only the part before the
     * damage was read: what went wrong and what may be missing. The open
     * still succeeds (ok) so the user gets back what survived. */
    std::string damage;
    /* Picture bytes for the assets in `doc`. Empty when the file linked a
     * picture that could not be read; the asset record is still there. */
    ImageStore images;
    /* SVG bytes and the scene parsed from them. Empty when a linked file
     * could not be read; the asset record is still in `doc`. */
    VectorStore vectors;
};

bool save_document(const PageDoc &doc, const FontLibrary &fonts, const std::string &path,
                   const SaveOptions &opts, std::string *error = nullptr,
                   const ImageStore *images = nullptr,
                   const VectorStore *vectors = nullptr,
                   std::vector<std::string> *warnings = nullptr);
/* `installed` decides which linked fonts are needed: a family already
 * installed is used as is. With `load_linked` false, linked pictures are
 * registered in OpenResult::images without being read (their metadata comes
 * from the document); an AssetManager loads them as they come on screen. */
/* `progress(done, total)` reports graphics decoded, from this thread a few
 * times a second, while a publication with large placed PDFs opens. */
OpenResult open_document(const std::string &path, const FontLibrary &installed,
                         bool load_linked = true,
                         const std::function<void(size_t done, size_t total)> &progress = {});

/* The document.json text for a document (tests and debugging).
 * `images` supplies picture bytes when an asset is embedded. */
std::string document_json(const PageDoc &doc, const FontLibrary &fonts, const SaveOptions &opts,
                          const ImageStore *images = nullptr,
                          const VectorStore *vectors = nullptr);

} // namespace pagemade
