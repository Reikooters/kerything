// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  derickso <https://github.com/derickso>

#include "PreviewPane.h"

#include <algorithm>
#include <cerrno>
#include <memory>
#include <sys/stat.h>

#include <QApplication>
#include <QBuffer>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QImage>
#include <QImageReader>
#include <QLocale>
#include <QMimeDatabase>
#include <QMimeType>
#include <QPaintEvent>
#include <QPainter>
#include <QSet>
#include <QSizePolicy>
#include <QStandardPaths>
#include <QStyle>
#include <QtConcurrent>
#include <QVBoxLayout>

#ifdef KERYTHING_WITH_KF6
#include <KIO/UDSEntry>
#endif

namespace {
    QString metadataWithWarningIcon(QString html)
    {
        const QString marker = QStringLiteral("&#9888;&#65038;");
        if (!html.contains(marker)) {
            return html;
        }

        const QPixmap pixmap = QIcon::fromTheme(
            QStringLiteral("dialog-warning"),
            QIcon::fromTheme(QStringLiteral("emblem-warning"),
                             QApplication::style()->standardIcon(QStyle::SP_MessageBoxWarning))
        ).pixmap(16, 16);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        if (buffer.open(QIODevice::WriteOnly) && pixmap.save(&buffer, "PNG")) {
            html.replace(marker, QStringLiteral(
                "<img src=\"data:image/png;base64,%1\" width=\"16\" height=\"16\" "
                "style=\"vertical-align: middle;\" alt=\"Warning\">"
            ).arg(QString::fromLatin1(bytes.toBase64())));
        }
        return html;
    }
}

// --- PreviewImageWidget (Dolphin-style custom paint viewer) ---

PreviewImageWidget::PreviewImageWidget(QWidget* parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMinimumSize(100, 100);
}

void PreviewImageWidget::setPixmap(const QPixmap& pixmap, bool isIcon)
{
    text_.clear();
    pixmap_ = pixmap;
    isIcon_ = isIcon;
    update();
}

void PreviewImageWidget::setText(const QString& text)
{
    pixmap_ = QPixmap();
    text_ = text;
    isIcon_ = false;
    update();
}

void PreviewImageWidget::clear()
{
    pixmap_ = QPixmap();
    text_.clear();
    isIcon_ = false;
    update();
}

void PreviewImageWidget::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);

    if (!text_.isEmpty() && pixmap_.isNull()) {
        painter.setPen(palette().color(QPalette::PlaceholderText));
        painter.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, text_);
        return;
    }

    if (pixmap_.isNull()) {
        return;
    }

    const QSize baseSize = pixmap_.deviceIndependentSize().toSize();
    if (baseSize.isEmpty()) {
        return;
    }

    QSize targetSize;
    if (isIcon_) {
        // Fallback file type icons stay at their crisp native resolution
        targetSize = baseSize;
        if (targetSize.width() > width() || targetSize.height() > height()) {
            targetSize = targetSize.scaled(size(), Qt::KeepAspectRatio);
        }
    } else {
        // Previews scale to fill the available area maintaining aspect ratio
        targetSize = baseSize.scaled(size(), Qt::KeepAspectRatio);
    }

    // Centered horizontally and vertically
    const int x = (width() - targetSize.width()) / 2;
    const int y = (height() - targetSize.height()) / 2;
    const QRect targetRect(x, y, targetSize.width(), targetSize.height());

    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawPixmap(targetRect, pixmap_);
}

// --- PreviewPane ---

const QMimeDatabase& PreviewPane::mimeDatabase()
{
    static const QMimeDatabase database;
    return database;
}

namespace {
    const QString& cachedFfmpegThumbnailerPath()
    {
        static const QString path =
            QStandardPaths::findExecutable(QStringLiteral("ffmpegthumbnailer"));
        return path;
    }

    const QString& cachedFfmpegPath()
    {
        static const QString path =
            QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        return path;
    }
}

QMimeType PreviewPane::mimeTypeForFile(const QFileInfo& fileInfo, bool allowContentFallback)
{
    QMimeType mime = mimeDatabase().mimeTypeForFile(
        fileInfo.fileName(),
        QMimeDatabase::MatchExtension
    );
    if (allowContentFallback && mime.isDefault() && fileInfo.isFile()) {
        mime = mimeDatabase().mimeTypeForFile(fileInfo);
    }
    return mime;
}

bool PreviewPane::isImageFile(const QFileInfo& fileInfo, bool allowContentFallback)
{
    static const QSet<QString> imageExtensions = {
        QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
        QStringLiteral("webp"), QStringLiteral("bmp"), QStringLiteral("gif"),
        QStringLiteral("svg"), QStringLiteral("svgz"), QStringLiteral("tif"),
        QStringLiteral("tiff"), QStringLiteral("ico"), QStringLiteral("avif"),
        QStringLiteral("heic"), QStringLiteral("heif"), QStringLiteral("jxl"),
        QStringLiteral("qoi"), QStringLiteral("tga"), QStringLiteral("ppm"),
        QStringLiteral("cr2"), QStringLiteral("nef"), QStringLiteral("arw"),
        QStringLiteral("dng")
    };

    if (imageExtensions.contains(fileInfo.suffix().toLower())) {
        return true;
    }

    const QMimeType mime = mimeTypeForFile(fileInfo, allowContentFallback);
    return mime.name().startsWith(QStringLiteral("image/"));
}

bool PreviewPane::isVideoFile(const QFileInfo& fileInfo, bool allowContentFallback)
{
    static const QSet<QString> videoExtensions = {
        QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("avi"),
        QStringLiteral("mov"), QStringLiteral("wmv"), QStringLiteral("flv"),
        QStringLiteral("webm"), QStringLiteral("m4v"), QStringLiteral("mpg"),
        QStringLiteral("mpeg"), QStringLiteral("m2v"), QStringLiteral("3gp"),
        QStringLiteral("3g2"), QStringLiteral("ts"), QStringLiteral("mts"),
        QStringLiteral("m2ts"), QStringLiteral("ogv"), QStringLiteral("vob")
    };

    if (videoExtensions.contains(fileInfo.suffix().toLower())) {
        return true;
    }

    const QMimeType mime = mimeTypeForFile(fileInfo, allowContentFallback);
    return mime.name().startsWith(QStringLiteral("video/"));
}

bool PreviewPane::isAudioFile(const QFileInfo& fileInfo, bool allowContentFallback)
{
    static const QSet<QString> audioExtensions = {
        QStringLiteral("mp3"), QStringLiteral("m4a"), QStringLiteral("aac"),
        QStringLiteral("flac"), QStringLiteral("ogg"), QStringLiteral("oga"),
        QStringLiteral("opus"), QStringLiteral("wav"), QStringLiteral("wma"),
        QStringLiteral("alac"), QStringLiteral("aiff"), QStringLiteral("aif"),
        QStringLiteral("ape"), QStringLiteral("mpc"), QStringLiteral("tta"),
        QStringLiteral("wv")
    };

    if (audioExtensions.contains(fileInfo.suffix().toLower())) {
        return true;
    }

    const QMimeType mime = mimeTypeForFile(fileInfo, allowContentFallback);
    return mime.name().startsWith(QStringLiteral("audio/"));
}

PreviewPane::PreviewPane(QWidget* parent)
    : QFrame(parent)
{
    setFrameStyle(QFrame::NoFrame);
    setMinimumWidth(220);

    memoryCache_.setMaxCost(64 * 1024);

    debounceTimer_.setSingleShot(true);
    debounceTimer_.setInterval(150);
    connect(&debounceTimer_, &QTimer::timeout, this, &PreviewPane::onDebounceTimeout);

    auto* rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(8, 8, 8, 8);
    rootLayout->setSpacing(8);

    // Title label: spans full width and word-wraps long unbroken names
    titleLabel_ = new QLabel(QStringLiteral("Preview"), this);
    QFont titleFont = titleLabel_->font();
    titleFont.setBold(true);
    titleLabel_->setFont(titleFont);
    titleLabel_->setWordWrap(true);
    titleLabel_->setTextFormat(Qt::RichText);
    titleLabel_->setTextInteractionFlags(Qt::NoTextInteraction);
    rootLayout->addWidget(titleLabel_, 0);

    // Custom Dolphin-style preview viewer widget
    previewImageWidget_ = new PreviewImageWidget(this);
    rootLayout->addWidget(previewImageWidget_, 1);

    // Separator line
    auto* separator = new QFrame(this);
    separator->setFrameShape(QFrame::HLine);
    separator->setFrameShadow(QFrame::Sunken);
    rootLayout->addWidget(separator);

    // Metadata details label
    metadataLabel_ = new QLabel(this);
    metadataLabel_->setWordWrap(true);
    metadataLabel_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    metadataLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    metadataLabel_->setContentsMargins(0, 0, 0, 0);
    rootLayout->addWidget(metadataLabel_, 0);

    clearPreview();
}

PreviewPane::~PreviewPane()
{
    ++previewGeneration_;
    cancelCurrentJob(true);
    for (QProcess* childProcess : findChildren<QProcess*>()) {
        if (childProcess && childProcess->state() != QProcess::NotRunning) {
            childProcess->disconnect(this);
            childProcess->kill();
            childProcess->waitForFinished(500);
        }
    }
    cancelImageLoad();
    debounceTimer_.stop();
    memoryCache_.clear();
}

void PreviewPane::clearPreview(const QString& placeholder)
{
    ++previewGeneration_;

    cancelCurrentJob();
    cancelImageLoad();
    debounceTimer_.stop();
    currentUrl_.clear();
    currentCacheKey_.clear();
    currentMetadataText_.clear();
    currentIndexedMetadata_.reset();
    hasDisplayedPreview_ = false;
    displayedCacheKey_.clear();
    displayedDimensions_ = {};

    titleLabel_->setText(QStringLiteral("<span style='word-break: break-all;'>Preview</span>"));
    titleLabel_->setToolTip(QString());

    previewImageWidget_->setText(placeholder);
    metadataLabel_->clear();
}

void PreviewPane::showUnmounted()
{
    ++previewGeneration_;

    cancelCurrentJob();
    cancelImageLoad();
    debounceTimer_.stop();
    currentUrl_.clear();
    currentCacheKey_.clear();
    currentMetadataText_.clear();
    currentIndexedMetadata_.reset();
    hasDisplayedPreview_ = false;
    displayedCacheKey_.clear();
    displayedDimensions_ = {};

    titleLabel_->setText(QStringLiteral("<span style='word-break: break-all;'>Preview (Unmounted)</span>"));
    titleLabel_->setToolTip(QString());

    previewImageWidget_->setText(
        QStringLiteral("This item is on an unmounted device.\nMount the device to view previews.")
    );
    metadataLabel_->clear();
}

void PreviewPane::previewUrl(
    const QUrl& url,
    const std::optional<PreviewMetadata>& indexedMetadata
)
{
    // Deduplicate only preparation in flight, never suppress freshness validation
    // just because a preview is already displayed.
    if (currentUrl_ == url && preparing_ && currentIndexedMetadata_ == indexedMetadata) {
        return;
    }

    const bool keepDisplayed = currentUrl_ == url && hasDisplayedPreview_;

    ++previewGeneration_;

    cancelCurrentJob();
    cancelImageLoad();
    debounceTimer_.stop();

    currentUrl_ = url;
    currentCacheKey_.clear();
    currentIndexedMetadata_ = indexedMetadata;
    hasDisplayedPreview_ = keepDisplayed;
    preparing_ = true;
    prepared_ = {};

    const QString localFilePath = url.toLocalFile();
    const QFileInfo fileInfo(localFilePath);

    const QString titleText =
        indexedMetadata && !indexedMetadata->fileName.isEmpty()
            ? indexedMetadata->fileName
            : fileInfo.fileName();

    const QString toolTipText =
        indexedMetadata && !indexedMetadata->displayPath.isEmpty()
            ? indexedMetadata->displayPath
            : fileInfo.absoluteFilePath();

    titleLabel_->setText(QStringLiteral("<span style='word-break: break-all;'>%1</span>")
        .arg(titleText.toHtmlEscaped()));
    titleLabel_->setToolTip(toolTipText);

    if (!keepDisplayed) {
        displayedCacheKey_.clear();
        displayedDimensions_ = {};
        QString metaText = indexedMetadata
            ? generateMetadataHtml(fileInfo, indexedMetadata)
            : QStringLiteral("Loading metadata...");
        if (isImageUrl(url, currentIndexedMetadata_)) {
            metaText = metadataHtmlWithDimensionsPlaceholder(metaText);
        }
        currentMetadataText_ = metaText;
        metadataLabel_->setText(metadataWithWarningIcon(metaText));
        previewImageWidget_->setText(QStringLiteral("Loading preview..."));
    }

    debounceTimer_.start();
}

void PreviewPane::onDebounceTimeout()
{
    if (!currentUrl_.isValid()) {
        return;
    }

    const quint64 generation = previewGeneration_;
    const QUrl url = currentUrl_;
    const int targetWidth = previewTargetWidth();
    const auto indexedMetadata = currentIndexedMetadata_;
    auto result = std::make_shared<PreparedPreview>();
    previewWork_.submit([url, targetWidth, indexedMetadata, result](const PreviewWorkQueue::Cancellation& cancelled) {
        if (!url.isLocalFile()) {
            return;
        }
        const QFileInfo fileInfo(url.toLocalFile());
        result->cacheKey = previewCacheKey(url, targetWidth, &result->metadataError);
        if (cancelled->load()) {
            return;
        }
        if (result->metadataError != 0) {
            result->metadataText = generateMetadataHtmlWithOptionalDimensions(
                fileInfo, std::nullopt, indexedMetadata, false);
            if (indexedMetadata) {
                result->metadataText += QStringLiteral("<p>Metadata from index - may be outdated.</p>");
            }
            QString reason;
            switch (result->metadataError) {
            case EACCES:
            case EPERM:
                reason = QStringLiteral("Permission denied");
                break;
            case ENOENT:
            case ENOTDIR:
                reason = QStringLiteral("File not found");
                break;
            default:
                reason = QStringLiteral("File information unavailable");
                break;
            }
            result->metadataText += QStringLiteral("<p>&#9888;&#65038; Cannot access file to generate preview: %1.</p>")
                .arg(reason.toHtmlEscaped());
            result->mime = mimeDatabase().mimeTypeForFile(fileInfo.fileName(), QMimeDatabase::MatchExtension);
            return;
        }
        result->regular = fileInfo.isFile();
        result->directory = fileInfo.isDir();
        PreviewMetadata liveMetadata = indexedMetadata.value_or(PreviewMetadata{});
        liveMetadata.fileName = fileInfo.fileName();
        if (liveMetadata.displayPath.isEmpty()) {
            liveMetadata.displayPath = fileInfo.absoluteFilePath();
        }
        liveMetadata.size = fileInfo.size();
        liveMetadata.modificationTime = std::max<qint64>(0, fileInfo.lastModified().toSecsSinceEpoch());
        liveMetadata.isDirectory = result->directory;
        liveMetadata.isSymlink = fileInfo.isSymLink();
        result->metadataText = generateMetadataHtml(fileInfo, liveMetadata);
        result->mime = mimeTypeForFile(fileInfo, result->regular);
        if (cancelled->load() || !result->regular) {
            return;
        }
#ifdef KERYTHING_WITH_KF6
        // A known file type initializes the item without a lazy local stat.
        // Deliberately omit mtime: KIO 6.33's batch cache lookup ignores Scaled,
        // but requires a valid item mtime. Generation still stats asynchronously.
        KIO::UDSEntry entry;
        entry.fastInsert(KIO::UDSEntry::UDS_NAME, fileInfo.fileName());
        entry.fastInsert(KIO::UDSEntry::UDS_FILE_TYPE, S_IFREG);
        entry.fastInsert(KIO::UDSEntry::UDS_SIZE, fileInfo.size());
        entry.fastInsert(KIO::UDSEntry::UDS_MIME_TYPE, result->mime.name());
        result->item = KFileItem(entry, url);
        if (cancelled->load()) {
            return;
        }
#endif
        result->image = isImageFile(fileInfo) || result->mime.name().startsWith(QStringLiteral("image/"));
        result->video = isVideoFile(fileInfo) || result->mime.name().startsWith(QStringLiteral("video/"));
        result->audio = isAudioFile(fileInfo) || result->mime.name().startsWith(QStringLiteral("audio/"));
        if ((result->video || result->audio) && !cancelled->load()) {
            result->thumbnailer = cachedFfmpegThumbnailerPath();
            if (!cancelled->load()) {
                result->ffmpeg = cachedFfmpegPath();
            }
        }
    }, [this, url, generation, result]() {
        if (generation != previewGeneration_ || currentUrl_ != url) {
            return;
        }
        prepared_ = *result;
        currentCacheKey_ = result->cacheKey;
        currentMetadataText_ = result->metadataText;
        if (prepared_.image) {
            currentMetadataText_ = metadataHtmlWithDimensionsPlaceholder(currentMetadataText_);
        } else if (isImageUrl(url, currentIndexedMetadata_)) {
            currentMetadataText_ = metadataHtmlWithDimensionsUnknown(currentMetadataText_);
        }
        if (hasDisplayedPreview_ && !currentCacheKey_.isEmpty()
            && currentCacheKey_ == displayedCacheKey_) {
            const QString meta = prepared_.image
                ? metadataHtmlWithDimensions(currentMetadataText_, displayedDimensions_)
                : currentMetadataText_;
            const QString html = metadataWithWarningIcon(meta);
            if (metadataLabel_->text() != html) {
                metadataLabel_->setText(html);
            }
            preparing_ = false;
            return;
        }
        hasDisplayedPreview_ = false;
        displayedCacheKey_.clear();
        if (!currentCacheKey_.isEmpty()) {
            if (PreviewCacheEntry* cached = memoryCache_.object(currentCacheKey_)) {
                const QString meta = prepared_.image
                    ? metadataHtmlWithDimensions(currentMetadataText_, cached->dimensions)
                    : currentMetadataText_;
                setPreviewContent(cached->pixmap, meta, cached->isIcon);
                return;
            }
        }
        metadataLabel_->setText(metadataWithWarningIcon(currentMetadataText_));
        startPreparedPreview(generation);
    });
}

void PreviewPane::startPreparedPreview(quint64 generation)
{
    if (!prepared_.regular) {
        showThemeIcon(currentUrl_, currentMetadataText_, generation);
        return;
    }

#ifdef KERYTHING_WITH_KF6
    cancelCurrentJob();

    KFileItemList items;
    items.append(prepared_.item);

    const QStringList plugins = KIO::PreviewJob::availablePlugins();

    // Request high-resolution preview matching pane width and screen DPI
    const int reqWidth = previewTargetWidth();
    const QSize targetSize(reqWidth, reqWidth);

    auto* job = KIO::filePreview(items, targetSize, &plugins);
    // The freedesktop thumbnail cache uses second-resolution mtimes; let our
    // live-validated memory cache own freshness instead.
    job->setScaleType(KIO::PreviewJob::Scaled);
    job->setDevicePixelRatio(devicePixelRatioF());
    currentJob_ = job;

    connect(job, &KIO::PreviewJob::gotPreview, this,
            [this, url = currentUrl_, cacheKey = currentCacheKey_, meta = currentMetadataText_, generation](const KFileItem& /*item*/, const QPixmap& preview) {
                if (generation != previewGeneration_ || currentUrl_ != url) {
                    return;
                }

                if (!preview.isNull()) {
                    const bool sourceIsImage = prepared_.image;
                    if (!sourceIsImage) {
                        const QString finalMeta = isImageUrl(url, currentIndexedMetadata_)
                            ? metadataHtmlWithDimensionsUnknown(meta)
                            : meta;
                        cachePreview(cacheKey, preview, false);
                        setPreviewContent(preview, finalMeta, false);
                        return;
                    }

                    // Show thumbnail immediately and read image dimensions off the GUI thread.
                    setPreviewContent(preview, meta, false);

                    auto dimensions = std::make_shared<QSize>();
                    previewWork_.submit([url, dimensions](const PreviewWorkQueue::Cancellation& cancelled) {
                        if (!cancelled->load()) {
                            *dimensions = imageDimensions(url, cancelled);
                        }
                    }, [this, url, cacheKey, meta, generation, preview, dimensions]() {
                        if (generation != previewGeneration_ || currentUrl_ != url) {
                            return;
                        }
                        const QString metadataText =
                            metadataHtmlWithDimensions(meta, *dimensions);
                        cachePreview(cacheKey, preview, false, *dimensions);
                        displayedCacheKey_ = cacheKey;
                        displayedDimensions_ = *dimensions;
                        metadataLabel_->setText(metadataWithWarningIcon(metadataText));
                    });
                }
            });

    connect(job, &KIO::PreviewJob::failed, this,
            [this, url = currentUrl_, meta = currentMetadataText_, generation](const KFileItem& /*item*/) {
                if (generation != previewGeneration_ || currentUrl_ != url) {
                    return;
                }

                generateFallbackOrIcon(url, meta, generation);
            });
#else
    generateFallbackOrIcon(currentUrl_, currentMetadataText_, generation);
#endif
}

void PreviewPane::generateFallbackOrIcon(const QUrl& url, const QString& meta, quint64 generation)
{
    if (generation != previewGeneration_ || currentUrl_ != url) {
        return;
    }

    const QString localPath = url.toLocalFile();

    if (!prepared_.regular) {
        const QString finalMeta = isImageUrl(url, currentIndexedMetadata_)
            ? metadataHtmlWithDimensionsUnknown(meta)
            : meta;
        showThemeIcon(url, finalMeta, generation);
        return;
    }

    if (prepared_.video) {
        generateVideoThumbnail(url, meta, generation);
        return;
    }

    if (prepared_.audio) {
        generateAudioThumbnail(url, meta, generation);
        return;
    }

    if (prepared_.image) {
        const QString cacheKey = currentCacheKey_;
        const int targetW = previewTargetWidth();
        auto result = std::make_shared<ImageLoadResult>();
        result->url = url;
        result->cacheKey = cacheKey;
        result->metadataText = meta;
        result->generation = generation;

        previewWork_.submit([localPath, targetW, result](const PreviewWorkQueue::Cancellation& cancelled) {
            // Recheck immediately before opening: the path may have changed since preparation.
            if (cancelled->load() || !QFileInfo(localPath).isFile()) {
                return;
            }
            QFile file(localPath);
            if (!file.open(QIODevice::ReadOnly)) {
                result->errorText = QStringLiteral("<p>&#9888;&#65038; Cannot read image: %1.</p>")
                    .arg(file.errorString().toHtmlEscaped());
                return;
            }
            QImageReader reader(&file);
            reader.setAutoTransform(true);
            reader.setDecideFormatFromContent(true);
            if (cancelled->load()) {
                return;
            }
            const QSize origSize = reader.size();
            if (cancelled->load()) {
                return;
            }
            if (origSize.isValid()) {
                reader.setScaledSize(origSize.scaled(QSize(targetW, targetW), Qt::KeepAspectRatio));
            }
            result->dimensions = origSize;
            result->image = reader.read();
            if (result->image.isNull() && reader.error() == QImageReader::DeviceError) {
                result->errorText = QStringLiteral("<p>&#9888;&#65038; Cannot read image: %1.</p>")
                    .arg(reader.errorString().toHtmlEscaped());
            }
        }, [this, result]() {
            if (result->generation != previewGeneration_ || currentUrl_ != result->url) {
                return;
            }
            if (!result->image.isNull()) {
                const QPixmap pixmap = QPixmap::fromImage(result->image);
                const QString metadataText = metadataHtmlWithDimensions(result->metadataText, result->dimensions);
                cachePreview(result->cacheKey, pixmap, false, result->dimensions);
                setPreviewContent(pixmap, metadataText, false);
                return;
            }
            showThemeIcon(result->url, metadataHtmlWithDimensionsUnknown(result->metadataText) + result->errorText,
                          result->generation, result->errorText.isEmpty());
        });

        return;
    }

    showThemeIcon(url, meta, generation);
}

void PreviewPane::generateVideoThumbnail(const QUrl& url, const QString& meta, quint64 generation)
{
    if (generation != previewGeneration_ || currentUrl_ != url) {
        return;
    }

    const QString localPath = url.toLocalFile();
    const int thumbRes = previewTargetWidth();

    QString program = prepared_.thumbnailer;
    QStringList args;

    if (!program.isEmpty()) {
        args << QStringLiteral("-i") << localPath
             << QStringLiteral("-o") << QStringLiteral("/dev/stdout")
             << QStringLiteral("-s") << QString::number(thumbRes)
             << QStringLiteral("-c") << QStringLiteral("png");
    } else {
        program = prepared_.ffmpeg;
        if (!program.isEmpty()) {
            args << QStringLiteral("-loglevel") << QStringLiteral("error")
                 << QStringLiteral("-ss") << QStringLiteral("00:00:01")
                 << QStringLiteral("-i") << localPath
                 << QStringLiteral("-vframes") << QStringLiteral("1")
                 << QStringLiteral("-vf") << QStringLiteral("scale=%1:-1:force_original_aspect_ratio=decrease").arg(thumbRes)
                 << QStringLiteral("-c:v") << QStringLiteral("png")
                 << QStringLiteral("-f") << QStringLiteral("image2pipe")
                 << QStringLiteral("pipe:1");
        }
    }

    runExternalThumbnailCommand(url, meta, generation, program, args);
}

void PreviewPane::generateAudioThumbnail(const QUrl& url, const QString& meta, quint64 generation)
{
    if (generation != previewGeneration_ || currentUrl_ != url) {
        return;
    }

    const QString localPath = url.toLocalFile();
    const int thumbRes = previewTargetWidth();

    QString program = prepared_.thumbnailer;
    QStringList args;

    if (!program.isEmpty()) {
        args << QStringLiteral("-i") << localPath
             << QStringLiteral("-o") << QStringLiteral("/dev/stdout")
             << QStringLiteral("-s") << QString::number(thumbRes)
             << QStringLiteral("-c") << QStringLiteral("png");
    } else {
        program = prepared_.ffmpeg;
        if (!program.isEmpty()) {
            args << QStringLiteral("-loglevel") << QStringLiteral("error")
                 << QStringLiteral("-i") << localPath
                 << QStringLiteral("-map") << QStringLiteral("0:v:0")
                 << QStringLiteral("-frames:v") << QStringLiteral("1")
                 << QStringLiteral("-vf") << QStringLiteral("scale=%1:-1:force_original_aspect_ratio=decrease").arg(thumbRes)
                 << QStringLiteral("-c:v") << QStringLiteral("png")
                 << QStringLiteral("-f") << QStringLiteral("image2pipe")
                 << QStringLiteral("pipe:1");
        }
    }

    runExternalThumbnailCommand(url, meta, generation, program, args);
}

void PreviewPane::runExternalThumbnailCommand(
    const QUrl& url,
    const QString& meta,
    quint64 generation,
    const QString& program,
    const QStringList& args
)
{
    if (generation != previewGeneration_ || currentUrl_ != url) {
        return;
    }

    if (program.isEmpty()) {
        showThemeIcon(url, meta, generation);
        return;
    }

    cancelCurrentJob();

    auto* proc = new QProcess(this);
    currentProcess_ = proc;

    auto* timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    timeout->setInterval(10000);

    auto cleanedUp = std::make_shared<bool>(false);
    auto timedOut = std::make_shared<bool>(false);
    auto stderrTail = std::make_shared<QByteArray>();

    auto cleanupProcess = [this, proc, timeout, cleanedUp]() {
        if (*cleanedUp) {
            return false;
        }

        *cleanedUp = true;

        timeout->stop();

        if (currentProcess_ == proc) {
            currentProcess_ = nullptr;
        }

        proc->deleteLater();
        return true;
    };

    auto drainStderr = [proc, stderrTail]() {
        stderrTail->append(proc->readAllStandardError());

        static constexpr qsizetype MaxStderrBytes = 16 * 1024;
        if (stderrTail->size() > MaxStderrBytes) {
            stderrTail->remove(0, stderrTail->size() - MaxStderrBytes);
        }
    };

    connect(timeout, &QTimer::timeout, this,
            [proc, timedOut, drainStderr]() {
                if (proc->state() == QProcess::NotRunning) {
                    return;
                }

                *timedOut = true;
                drainStderr();
                proc->terminate();

                QTimer::singleShot(750, proc, [proc]() {
                    if (proc->state() != QProcess::NotRunning) {
                        proc->kill();
                    }
                });
            });

    connect(proc, &QProcess::readyReadStandardError, this, drainStderr);

    connect(proc, &QProcess::finished, this,
            [this, proc, url, meta, generation, cleanupProcess, drainStderr, timedOut](int exitCode, QProcess::ExitStatus exitStatus) {
                const QByteArray data = proc->readAllStandardOutput();
                drainStderr();

                if (!cleanupProcess()) {
                    return;
                }

                if (generation != previewGeneration_ || currentUrl_ != url) {
                    return;
                }

                if (!*timedOut &&
                    exitCode == 0 &&
                    exitStatus == QProcess::NormalExit &&
                    !data.isEmpty()) {
                    QImage img;
                    if (img.loadFromData(data)) {
                        const QPixmap pixmap = QPixmap::fromImage(img);

                        cachePreview(currentCacheKey_, pixmap, false);
                        setPreviewContent(pixmap, meta, false);
                        return;
                    }
                }

                showThemeIcon(url, meta, generation);
            });

    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, url, meta, generation, cleanupProcess, drainStderr](QProcess::ProcessError) {
                if (currentProcess_ != proc) {
                    return;
                }

                drainStderr();

                if (!cleanupProcess()) {
                    return;
                }

                if (generation == previewGeneration_ && currentUrl_ == url) {
                    showThemeIcon(url, meta, generation);
                }
            });

    proc->start(program, args);
    timeout->start();
}

void PreviewPane::showThemeIcon(const QUrl& url, const QString& meta, quint64 generation, bool cache)
{
    if (generation != previewGeneration_ || currentUrl_ != url) {
        return;
    }

    QIcon icon;
    if (prepared_.directory) {
        icon = QIcon::fromTheme(
            QStringLiteral("inode-directory"),
            QIcon::fromTheme(QStringLiteral("folder"))
        );
    } else {
        const QMimeType mimeType = prepared_.mime;
        icon = QIcon::fromTheme(mimeType.iconName());
        if (icon.isNull()) {
            icon = QIcon::fromTheme(mimeType.genericIconName());
        }
    }
    if (icon.isNull()) {
        icon = QIcon::fromTheme(QStringLiteral("unknown"));
    }

    const qreal dpr = devicePixelRatioF();
    const int logicalIconSize = 128;
    QPixmap pixmap = icon.pixmap(
        QSize(
            static_cast<int>(logicalIconSize * dpr),
            static_cast<int>(logicalIconSize * dpr)
        )
    );
    pixmap.setDevicePixelRatio(dpr);

    if (!pixmap.isNull()) {
        if (cache) {
            cachePreview(currentCacheKey_, pixmap, true);
        }
        setPreviewContent(pixmap, meta, true);
        return;
    }

    previewImageWidget_->setText(QStringLiteral("No preview available"));
    metadataLabel_->setText(metadataWithWarningIcon(meta));
    preparing_ = false;
}

QString PreviewPane::generateMetadataHtml(const QFileInfo& fileInfo)
{
    return generateMetadataHtmlWithOptionalDimensions(fileInfo, std::nullopt, std::nullopt);
}

QString PreviewPane::generateMetadataHtml(
    const QFileInfo& fileInfo,
    const std::optional<PreviewMetadata>& indexedMetadata
)
{
    return generateMetadataHtmlWithOptionalDimensions(fileInfo, std::nullopt, indexedMetadata);
}

QString PreviewPane::generateMetadataHtmlWithOptionalDimensions(
    const QFileInfo& fileInfo,
    const std::optional<QString>& dimensionsText,
    const std::optional<PreviewMetadata>& indexedMetadata,
    bool liveMetadataAvailable
) {
    QString typeStr;
    QString sizeStr;
    QString dateStr;
    QString pathStr;

    const QLocale locale;

    if (indexedMetadata) {
        if (indexedMetadata->isDirectory && indexedMetadata->isSymlink) {
            typeStr = QStringLiteral("Folder symlink");
        } else if (indexedMetadata->isDirectory) {
            typeStr = QStringLiteral("Folder");
        } else if (indexedMetadata->isSymlink) {
            typeStr = QStringLiteral("File symlink");
        } else {
            const QMimeType mime = mimeDatabase().mimeTypeForFile(
                indexedMetadata->fileName,
                QMimeDatabase::MatchExtension
            );
            typeStr = mime.comment().isEmpty() ? mime.name() : mime.comment();
        }

        sizeStr = indexedMetadata->isDirectory
            ? QStringLiteral("—")
            : locale.formattedDataSize(
                static_cast<qint64>(indexedMetadata->size),
                1,
                QLocale::DataSizeIecFormat
            );

        dateStr = indexedMetadata->modificationTime > 0
            ? QDateTime::fromSecsSinceEpoch(static_cast<qint64>(indexedMetadata->modificationTime))
                .toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"))
            : QStringLiteral("Unknown");

        pathStr = indexedMetadata->displayPath.isEmpty()
            ? fileInfo.absoluteFilePath()
            : indexedMetadata->displayPath;
    } else {
        const QMimeType mime = mimeDatabase().mimeTypeForFile(
            fileInfo.fileName(),
            QMimeDatabase::MatchExtension
        );
        typeStr = mime.comment().isEmpty() ? mime.name() : mime.comment();

        sizeStr = !liveMetadataAvailable
            ? QStringLiteral("Unknown")
            : fileInfo.isDir()
            ? QStringLiteral("—")
            : locale.formattedDataSize(fileInfo.size(), 1, QLocale::DataSizeIecFormat);

        dateStr = liveMetadataAvailable && fileInfo.lastModified().isValid()
            ? fileInfo.lastModified().toString(QStringLiteral("yyyy-MM-dd hh:mm:ss"))
            : QStringLiteral("Unknown");

        pathStr = fileInfo.absoluteFilePath();
    }

    QString html = QStringLiteral(
        "<table cellspacing='0' cellpadding='2' style='font-size: 9pt;'>"
        "<tr><td style='padding-right: 8px; color: palette(placeholder-text); white-space: nowrap;'>Type:</td><td>%1</td></tr>"
        "<tr><td style='padding-right: 8px; color: palette(placeholder-text); white-space: nowrap;'>Size:</td><td>%2</td></tr>"
        "<tr><td style='padding-right: 8px; color: palette(placeholder-text); white-space: nowrap;'>Modified:</td><td>%3</td></tr>"
    ).arg(
        typeStr.toHtmlEscaped(),
        sizeStr.toHtmlEscaped(),
        dateStr.toHtmlEscaped()
    );

    if (dimensionsText.has_value()) {
        html += QStringLiteral(
            "<tr data-kerything-dimensions='1'>"
            "<td style='padding-right: 8px; color: palette(placeholder-text); white-space: nowrap;'>Dimensions:</td>"
            "<td>%1</td></tr>"
        ).arg(dimensionsText->toHtmlEscaped());
    }

    html += QStringLiteral(
        "<tr><td style='padding-right: 8px; color: palette(placeholder-text); vertical-align: top; white-space: nowrap;'>Path:</td>"
        "<td style='word-break: break-all;'>%1</td></tr>"
        "</table>"
    ).arg(pathStr.toHtmlEscaped());

    return html;
}

QString PreviewPane::dimensionsTextForSize(const QSize& dimensions)
{
    return dimensions.isValid()
        ? QStringLiteral("%1 × %2").arg(dimensions.width()).arg(dimensions.height())
        : QStringLiteral("Unknown");
}

QString PreviewPane::metadataHtmlWithDimensions(const QString& metadataText, const QSize& dimensions)
{
    return metadataHtmlWithDimensionsText(metadataText, dimensionsTextForSize(dimensions));
}

QString PreviewPane::metadataHtmlWithDimensionsPlaceholder(const QString& metadataText)
{
    return metadataHtmlWithDimensionsText(
        metadataText,
        QStringLiteral("Loading…")
    );
}

QString PreviewPane::metadataHtmlWithDimensionsUnknown(const QString& metadataText)
{
    return metadataHtmlWithDimensionsText(
        metadataText,
        QStringLiteral("Unknown")
    );
}

QString PreviewPane::metadataHtmlWithDimensionsText(const QString& metadataText, const QString& dimensionsText)
{
    static const QString pathMarker = QStringLiteral(
        "<tr><td style='padding-right: 8px; color: palette(placeholder-text); vertical-align: top; white-space: nowrap;'>Path:</td>"
    );

    const qsizetype pathRowIndex = metadataText.indexOf(pathMarker);
    if (pathRowIndex < 0) {
        return metadataText;
    }

    const QString dimensionsRow = QStringLiteral(
        "<tr data-kerything-dimensions='1'>"
        "<td style='padding-right: 8px; color: palette(placeholder-text); white-space: nowrap;'>Dimensions:</td>"
        "<td>%1</td></tr>"
    ).arg(dimensionsText.toHtmlEscaped());

    const qsizetype existingDimensionsIndex =
        metadataText.indexOf(QStringLiteral("<tr data-kerything-dimensions='1'>"));

    if (existingDimensionsIndex >= 0) {
        const qsizetype existingDimensionsEnd =
            metadataText.indexOf(QStringLiteral("</tr>"), existingDimensionsIndex);

        if (existingDimensionsEnd >= 0) {
            QString html = metadataText;
            html.replace(
                existingDimensionsIndex,
                existingDimensionsEnd + 5 - existingDimensionsIndex,
                dimensionsRow
            );
            return html;
        }
    }

    QString html = metadataText;
    html.insert(pathRowIndex, dimensionsRow);
    return html;
}

void PreviewPane::setPreviewContent(const QPixmap& pixmap, const QString& metadataText, bool isIcon)
{
    hasDisplayedPreview_ = true;
    const PreviewCacheEntry* cached = memoryCache_.object(currentCacheKey_);
    displayedCacheKey_ = cached ? currentCacheKey_ : QString();
    displayedDimensions_ = cached ? cached->dimensions : QSize();
    preparing_ = false;
    previewImageWidget_->setPixmap(pixmap, isIcon);
    metadataLabel_->setText(metadataWithWarningIcon(metadataText));
}

void PreviewPane::cancelCurrentJob(bool forceImmediate)
{
#ifdef KERYTHING_WITH_KF6
    if (currentJob_) {
        currentJob_->kill();
        currentJob_ = nullptr;
    }
#endif
    if (currentProcess_) {
        QProcess* process = currentProcess_;
        currentProcess_ = nullptr;

        process->disconnect(this);

        if (process->state() != QProcess::NotRunning) {
            if (forceImmediate) {
                process->kill();
                process->waitForFinished(500);
                process->deleteLater();
                return;
            }

            // Terminate asynchronously so navigating away from a video/audio
            // file never stalls the GUI thread with waitForFinished().
            QPointer<QProcess> guarded(process);
            connect(process, &QProcess::finished, process, &QObject::deleteLater);
            connect(process, &QProcess::errorOccurred, process, [guarded](QProcess::ProcessError error) {
                if (guarded && error == QProcess::FailedToStart) {
                    guarded->deleteLater();
                }
            });
            process->terminate();
            QTimer::singleShot(100, process, [guarded]() {
                if (!guarded) {
                    return;
                }
                if (guarded->state() != QProcess::NotRunning) {
                    guarded->kill();
                } else {
                    guarded->deleteLater();
                }
            });
            return;
        }

        process->deleteLater();
    }
}

void PreviewPane::cancelImageLoad()
{
    // Preparation, dimensions, and decoding share the same cancellation domain.
    previewWork_.cancel();
    preparing_ = false;
}


void PreviewPane::cachePreview(const QString& cacheKey, const QPixmap& pixmap, bool isIcon, const QSize& dimensions)
{
    if (cacheKey.isEmpty() || pixmap.isNull()) {
        return;
    }

    memoryCache_.insert(
        cacheKey,
        new PreviewCacheEntry{
            .pixmap = pixmap,
            .dimensions = dimensions,
            .isIcon = isIcon
        },
        pixmapCacheCostKiB(pixmap)
    );
}

QString PreviewPane::previewCacheKey(
    const QUrl& url,
    int targetWidth,
    int* metadataError
)
{
    if (metadataError) {
        *metadataError = 0;
    }
    if (!url.isLocalFile()) {
        return {};
    }

    // Called only by preparation workers. Include target identity and nanosecond
    // change times so indexed second-resolution timestamps cannot hide rewrites.
    struct stat status {};
    const QByteArray path = QFile::encodeName(url.toLocalFile());
    if (::stat(path.constData(), &status) != 0) {
        const int error = errno;
        if (metadataError) {
            *metadataError = error;
        }
        return {};
    }
    if (!S_ISREG(status.st_mode)) {
        return {};
    }
    return url.toString() + QStringLiteral("|%1|%2|%3|%4|%5|%6|%7|%8")
        .arg(status.st_dev).arg(status.st_ino).arg(status.st_size)
        .arg(status.st_mtim.tv_sec).arg(status.st_mtim.tv_nsec)
        .arg(status.st_ctim.tv_sec).arg(status.st_ctim.tv_nsec).arg(targetWidth);
}

int PreviewPane::previewTargetWidth() const
{
    return std::clamp(
        static_cast<int>(previewImageWidget_->width() * devicePixelRatioF()),
        512,
        2048
    );
}

int PreviewPane::pixmapCacheCostKiB(const QPixmap& pixmap)
{
    if (pixmap.isNull()) {
        return 1;
    }

    const qint64 bytes =
        static_cast<qint64>(pixmap.width()) *
        static_cast<qint64>(pixmap.height()) *
        std::max(1, pixmap.depth()) /
        8;

    return static_cast<int>(std::max<qint64>(1, bytes / 1024));
}

bool PreviewPane::isImageUrl(
    const QUrl& url,
    const std::optional<PreviewMetadata>& indexedMetadata
)
{
    if (!url.isLocalFile()) {
        return false;
    }

    const QFileInfo fileInfo(url.toLocalFile());
    return (!indexedMetadata || !indexedMetadata->isDirectory) && isImageFile(fileInfo);
}

QSize PreviewPane::imageDimensions(const QUrl& url, const PreviewWorkQueue::Cancellation& cancelled)
{
    if (cancelled->load() || !url.isLocalFile()) {
        return {};
    }

    const QString localPath = url.toLocalFile();
    const QFileInfo fileInfo(localPath);

    if (!fileInfo.isFile() || cancelled->load() || !isImageFile(fileInfo, true) || cancelled->load()) {
        return {};
    }

    QImageReader reader(localPath);
    reader.setAutoTransform(true);
    reader.setDecideFormatFromContent(true);

    return cancelled->load() ? QSize{} : reader.size();
}