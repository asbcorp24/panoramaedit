#include <QComboBox>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <array>
#include <QOpenGLFramebufferObject>
#include <QSignalBlocker>
#include <QLabel>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QSlider>
#include <QCheckBox>
#include <QInputDialog>
#include <QStringList>
#include <QPushButton>
#include <QMessageBox>
#include "AiEngine.h"
#include <QCoreApplication>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "SphereView.h"
#include "SphericalLiquify.h"
#include "GpuImageProcessor.h"
#include <QMouseEvent>
#include <QImageReader>
#include <QFile>
#include <webp/decode.h>
#include <QEnterEvent>
#include <QWheelEvent>
#include <QOpenGLContext>
#include <QMatrix4x4>
#include <cmath>
#include <algorithm>
#include <cstring>
#include <vector>
#include <QPainter>
#include <QLineF>

namespace {
constexpr float PI = 3.14159265358979323846f;
constexpr float rad = PI / 180.0f;
float clampf(float x, float a, float b) { return std::clamp(x, a, b); }
QVector3D sphereDir(float longitude, float latitude) {
    return QVector3D(std::cos(latitude) * std::sin(longitude),
                     std::sin(latitude),
                     -std::cos(latitude) * std::cos(longitude));
}
}

SphereView::SphereView(QWidget *parent) : QOpenGLWidget(parent) {
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
}
SphereView::~SphereView() {
    if (context()) {
        makeCurrent();
        if (texture_) glDeleteTextures(1, &texture_);
        if (maskTexture_) glDeleteTextures(1, &maskTexture_);
        vertexArray_.destroy();
        vertexBuffer_.destroy();
        indexBuffer_.destroy();
        doneCurrent();
    }
}
void SphereView::setMode(Mode mode) {
    resetMesh();
    mode_ = mode;
    if (mode == Mode::Straighten) emit statusMessage(tr("Отметьте минимум три точки линии по порядку, затем примените."));
    if (mode == Mode::MeshWarp) emit statusMessage(tr("Сферическая сетка: щёлкните центр области, затем перетаскивайте голубые узлы. Угловые точки закреплены. Геометрия → Применить сетку — сохранить результат; Сбросить сетку — отменить."));
    if (mode == Mode::SphericalWarp) emit statusMessage(tr("Сферическая пластика: зажмите участок и потяните его. Радиус задаёт область влияния."));
    if (mode == Mode::SphericalStretch) emit statusMessage(tr("Растягивание: ведите кисть вдоль направления, в котором нужно вытянуть участок. Соседние области плавно сохраняются."));
    if (mode == Mode::SphericalCompress) emit statusMessage(tr("Сжатие: ведите кисть вдоль направления, в котором нужно собрать участок обратно."));
    roundCenter_.reset(); roundContour_.clear(); linePoints_.clear();
    if (mode == Mode::RoundObject) emit statusMessage(tr("Округление: щёлкните центр, затем точки контура; Enter — применить."));
    setCursor(mode == Mode::Navigate ? Qt::OpenHandCursor : Qt::CrossCursor);
    update(); // Refresh the angular brush outline on tool switches.
    if (mode == Mode::CloneStamp)
        emit statusMessage(tr("Штамп: Ctrl + щелчок левой кнопкой выбирает источник, затем рисуйте."));
    if (mode == Mode::AiSharpen || mode == Mode::AiInpaint)
        emit statusMessage(tr("Выделите участок левой кнопкой, затем нажмите «Применить ИИ»."));
}
void SphereView::setBrushRadius(double degrees) {
    brushRadius_ = std::clamp(degrees, 0.1, 30.0);
    if (meshCenter_) meshExtent_ = std::tan(float(brushRadius_) * rad);
    update(); // The outline follows manual radius input/slider immediately.
}
void SphereView::setModified(bool modified) {
    if (modified_ == modified) return;
    modified_ = modified;
    emit modifiedChanged(modified);
}
bool SphereView::openImage(const QString &path, QString *error) {
    QImageReader reader(path);
    reader.setDecideFormatFromContent(true);
    QImage loaded = reader.read();
    if (loaded.isNull()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly) && file.size() <= 512LL * 1024 * 1024) {
            const QByteArray bytes = file.readAll();
            const auto *data = reinterpret_cast<const uint8_t *>(bytes.constData());
            int w = 0, h = 0;
            if (WebPGetInfo(data, size_t(bytes.size()), &w, &h) &&
                w > 0 && h > 0 && qint64(w) * h <= 134217728) {
                QImage decoded(w, h, QImage::Format_RGBA8888);
                if (!decoded.isNull() && WebPDecodeRGBAInto(data, size_t(bytes.size()),
                    decoded.bits(), size_t(decoded.sizeInBytes()), decoded.bytesPerLine()))
                    loaded = decoded;
            }
        }
    }
    if (loaded.isNull()) {
        if (error) *error = tr("Не удалось прочитать изображение: %1\nПричина: %2\nПоддерживаемые форматы: %3").arg(path, reader.errorString(), QString::fromLatin1(QImageReader::supportedImageFormats().join(", ")));
        return false;
    }
    // Import projection wizard: source dimensions are unrestricted. Every
    // supported source is resampled into a canonical 2:1 equirectangular map
    // before it becomes the editable sphere texture.
    QDialog importDialog(this);
    importDialog.setWindowTitle(tr("Импорт изображения на сферу"));
    auto *form = new QFormLayout(&importDialog);
    auto *projection = new QComboBox(&importDialog);
    projection->addItems({
        tr("Эквиректангулярная 360° × 180°"),
        tr("Цилиндрическая 360°"),
        tr("Перспективная / прямолинейная"),
        tr("Рыбий глаз (fisheye, равноугольная)")
    });
    form->addRow(tr("Проекция исходника"), projection);
    auto *hfov = new QDoubleSpinBox(&importDialog);
    hfov->setRange(10.0, 360.0); hfov->setValue(360.0); hfov->setSuffix(QStringLiteral("°"));
    form->addRow(tr("Горизонтальный угол"), hfov);
    auto *vfov = new QDoubleSpinBox(&importDialog);
    vfov->setRange(10.0, 179.0); vfov->setValue(120.0); vfov->setSuffix(QStringLiteral("°"));
    form->addRow(tr("Вертикальный угол"), vfov);
    auto *fill = new QComboBox(&importDialog);
    fill->addItems({tr("Оставить отсутствующие области прозрачными"),
                    tr("Продлить крайние пиксели")});
    form->addRow(tr("Области вне исходника"), fill);
    auto *info = new QLabel(tr("Исходный размер: %1 × %2. Результат будет преобразован в 2:1 без требования к размеру исходника.")
        .arg(loaded.width()).arg(loaded.height()), &importDialog);
    info->setWordWrap(true); form->addRow(info);
    auto updateControls = [&] {
        const int mode = projection->currentIndex();
        hfov->setEnabled(mode == 2 || mode == 3);
        vfov->setEnabled(mode == 1 || mode == 2 || mode == 3);
        if (mode == 0) { hfov->setRange(360.0,360.0); vfov->setRange(180.0,180.0); }
        if (mode == 1) { hfov->setRange(360.0,360.0); vfov->setRange(10.0,179.0); }
        if (mode == 2) { hfov->setRange(10.0,170.0); vfov->setRange(10.0,170.0); }
        if (mode == 3) { hfov->setRange(10.0,360.0); vfov->setRange(10.0,360.0); }
        if (mode == 0) { hfov->setValue(360.0); vfov->setValue(180.0); }
        if (mode == 1) { hfov->setValue(360.0); vfov->setValue(120.0); }
        if (mode == 2) { hfov->setValue(120.0); vfov->setValue(90.0); }
        if (mode == 3) { hfov->setValue(180.0); vfov->setValue(180.0); }
    };
    connect(projection, &QComboBox::currentIndexChanged, &importDialog, updateControls);
    updateControls();
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &importDialog);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &importDialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &importDialog, &QDialog::reject);
    if (importDialog.exec() != QDialog::Accepted) return false;

    const int projectionMode = projection->currentIndex();
    const double horizontalFov = hfov->value() * PI / 180.0;
    const double verticalFov = vfov->value() * PI / 180.0;
    const bool extendEdges = fill->currentIndex() == 1;
    const int outputWidth = loaded.width();
    const int outputHeight = std::max(2, outputWidth / 2);
    QImage normalized(outputWidth, outputHeight, QImage::Format_RGBA8888);
    if (normalized.isNull()) {
        if (error) *error = tr("Недостаточно памяти для преобразования изображения %1 × %2.")
            .arg(outputWidth).arg(outputHeight);
        return false;
    }
    normalized.fill(Qt::transparent);
    const double tanHalfH = std::tan(horizontalFov * 0.5);
    const double tanHalfV = std::tan(verticalFov * 0.5);
    const double fisheyeMax = std::min(horizontalFov, verticalFov) * 0.5;
    for (int y = 0; y < outputHeight; ++y) {
        uchar *dst = normalized.scanLine(y);
        const double latitude = (0.5 - (y + 0.5) / outputHeight) * PI;
        const double cosLat = std::cos(latitude), sinLat = std::sin(latitude);
        for (int x = 0; x < outputWidth; ++x) {
            const double longitude = ((x + 0.5) / outputWidth - 0.5) * 2.0 * PI;
            double sx = -1.0, sy = -1.0;
            if (projectionMode == 0) {
                sx = (x + 0.5) * loaded.width() / double(outputWidth) - 0.5;
                sy = (y + 0.5) * loaded.height() / double(outputHeight) - 0.5;
            } else if (projectionMode == 1) {
                const double v = std::tan(latitude) / std::max(1e-9, tanHalfV);
                if (std::abs(v) <= 1.0) {
                    sx = (longitude / (2.0 * PI) + 0.5) * loaded.width() - 0.5;
                    sy = (0.5 - v * 0.5) * loaded.height() - 0.5;
                }
            } else if (projectionMode == 2) {
                const double forward = cosLat * std::cos(longitude);
                if (forward > 1e-8 && std::abs(longitude) < horizontalFov * 0.5) {
                    const double px = std::tan(longitude) / std::max(1e-9, tanHalfH);
                    const double py = std::tan(latitude) / std::max(1e-9, tanHalfV * forward);
                    if (std::abs(px) <= 1.0 && std::abs(py) <= 1.0) {
                        sx = (px * 0.5 + 0.5) * loaded.width() - 0.5;
                        sy = (0.5 - py * 0.5) * loaded.height() - 0.5;
                    }
                }
            } else {
                const double theta = std::acos(std::clamp(cosLat * std::cos(longitude), -1.0, 1.0));
                if (theta <= fisheyeMax) {
                    const double radius = fisheyeMax > 1e-9 ? theta / fisheyeMax : 0.0;
                    const double vx = cosLat * std::sin(longitude);
                    const double vy = -sinLat;
                    const double az = std::atan2(vy, vx);
                    const double px = 0.5 + radius * std::cos(az) * 0.5;
                    const double py = 0.5 + radius * std::sin(az) * 0.5;
                    sx = px * loaded.width() - 0.5;
                    sy = py * loaded.height() - 0.5;
                }
            }
            if (sx < 0.0 || sy < 0.0 || sx >= loaded.width() - 1 || sy >= loaded.height() - 1) {
                if (extendEdges) {
                    sx = std::clamp(sx, 0.0, double(loaded.width() - 1));
                    sy = std::clamp(sy, 0.0, double(loaded.height() - 1));
                } else continue;
            }
            const int x0 = int(sx), y0 = int(sy);
            const int x1 = std::min(x0 + 1, loaded.width() - 1);
            const int y1 = std::min(y0 + 1, loaded.height() - 1);
            const double fx = sx - x0, fy = sy - y0;
            const QColor a = loaded.pixelColor(x0, y0), b = loaded.pixelColor(x1, y0);
            const QColor c = loaded.pixelColor(x0, y1), d = loaded.pixelColor(x1, y1);
            auto channel = [&](int av, int bv, int cv, int dv) {
                return int(std::lround((av * (1.0-fx) + bv*fx)*(1.0-fy) +
                                       (cv * (1.0-fx) + dv*fx)*fy));
            };
            const int k = x * 4;
            dst[k] = uchar(channel(a.red(),b.red(),c.red(),d.red()));
            dst[k+1] = uchar(channel(a.green(),b.green(),c.green(),d.green()));
            dst[k+2] = uchar(channel(a.blue(),b.blue(),c.blue(),d.blue()));
            dst[k+3] = uchar(channel(a.alpha(),b.alpha(),c.alpha(),d.alpha()));
        }
    }
    loaded = std::move(normalized);
    roundCenter_.reset(); roundContour_.clear(); linePoints_.clear();
    resetMesh();
    extraLayers_.clear(); selectedExtraLayer_=-1; objectSelection_={}; objectSelecting_=objectDragging_=false;
    baseImage_ = loaded.convertToFormat(QImage::Format_RGBA8888);
    editLayer_ = QImage(baseImage_.size(), QImage::Format_RGBA8888);
    editLayer_.fill(Qt::transparent);
    composite_ = baseImage_;
    cloneSnapshot_ = {};
    aiMask_ = {};
    aiMaskDirty_ = {};
    hasAiSelection_ = false;
    fullMaskDirty_ = true;
    cloneSource_.reset();
    undoStack_.clear();
    redoStack_.clear();
    revision_ = savedRevision_ = 0;
    nextRevision_ = 1;
    ++documentId_;
    strokeHasChanged_ = false;
    yaw_ = pitch_ = 0;
    fullTextureDirty_ = true;
    partialTextureDirty_ = {};
    setModified(false);
    update();
    emit imageChanged();
    return true;
}
bool SphereView::saveImage(const QString &path) {
    if (meshCenter_) applyMesh();
    if (composite_.isNull() || !composite_.save(path)) return false;
    savedRevision_ = revision_;
    setModified(false);
    return true;
}
void SphereView::pushUndo() {
    if (editLayer_.isNull()) return;
    if (undoStack_.size() >= historyLimit_) undoStack_.removeFirst();
    undoStack_.push_back({editLayer_,baseImage_,extraLayers_,objectSelection_,selectedExtraLayer_,revision_});
    redoStack_.clear();
}
void SphereView::setBaseLayerVisible(bool visible) {
    baseLayerVisible_=visible;
    refreshComposite();
}
void SphereView::setEditLayerVisible(bool visible) {
    editLayerVisible_=visible;
    refreshComposite();
}
void SphereView::setEditLayerOpacity(int percent) {
    editLayerOpacity_=std::clamp(percent,0,100);
    refreshComposite();
}
void SphereView::createLayer() {
    if(baseImage_.isNull())return;
    pushUndo();
    baseImage_=composite_;
    editLayer_.fill(Qt::transparent);
    baseLayerVisible_=true;editLayerVisible_=true;editLayerOpacity_=100;
    revision_=nextRevision_++;refreshComposite();
    emit statusMessage(tr("Создан новый прозрачный слой."));
}
void SphereView::mergeLayers() {
    if(baseImage_.isNull())return;
    pushUndo();
    baseImage_=composite_;
    editLayer_.fill(Qt::transparent);
    extraLayers_.clear();selectedExtraLayer_=-1;
    revision_=nextRevision_++;refreshComposite();
    emit statusMessage(tr("Все слои сведены в фоновый слой."));
}
bool SphereView::addImageLayer(const QString &path) {
    QImageReader reader(path);reader.setAutoTransform(true);
    QImage image=reader.read();
    if(image.isNull()||baseImage_.isNull())return false;
    image=image.convertToFormat(QImage::Format_RGBA8888).scaled(baseImage_.size(),Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    pushUndo();
    extraLayers_.push_back({QFileInfo(path).completeBaseName(),image,image,{},true,true,100});
    selectedExtraLayer_=extraLayers_.size()-1;
    revision_=nextRevision_++;refreshComposite();
    emit statusMessage(tr("Изображение добавлено отдельным слоем."));
    return true;
}
void SphereView::selectExtraLayer(int index) {
    selectedExtraLayer_=(index>=0&&index<extraLayers_.size())?index:-1;
}
QStringList SphereView::extraLayerNames() const {
    QStringList names;for(const auto &layer:extraLayers_)names<<layer.name;return names;
}
void SphereView::moveSelectedLayer(int dx,int dy) {
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    auto &layer=extraLayers_[selectedExtraLayer_];if(layer.originalImage.isNull())layer.originalImage=layer.image;
    pushUndo();layer.offsetX+=dx;layer.offsetY+=dy;
    QImage moved(layer.image.size(),QImage::Format_RGBA8888);moved.fill(Qt::transparent);
    for(int y=0;y<moved.height();++y){int sy=y-layer.offsetY;if(sy<0||sy>=moved.height())continue;const auto *src=layer.originalImage.constScanLine(sy);auto *dst=moved.scanLine(y);
        for(int x=0;x<moved.width();++x){int sx=(x-layer.offsetX)%moved.width();if(sx<0)sx+=moved.width();std::memcpy(dst+x*4,src+sx*4,4);}}
    layer.image=std::move(moved);revision_=nextRevision_++;refreshComposite();
}
void SphereView::mirrorSelectedLayer(bool horizontal) {
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    auto &layer=extraLayers_[selectedExtraLayer_];if(layer.originalImage.isNull())layer.originalImage=layer.image;
    pushUndo();if(horizontal)layer.flipH=!layer.flipH;else layer.flipV=!layer.flipV;
    setObjectTransform(layer.scale,layer.rotation,layer.flipH,layer.flipV);
}
void SphereView::featherObjectSelection(int radiusPixels){
    if(objectSelection_.isNull()||radiusPixels<=0)return;
    QImage src=objectSelection_.convertToFormat(QImage::Format_Grayscale8),tmp(src.size(),QImage::Format_Grayscale8),out(src.size(),QImage::Format_Grayscale8);
    const int w=src.width(),h=src.height(),r=std::clamp(radiusPixels,1,128);
    for(int y=0;y<h;++y){const uchar *row=src.constScanLine(y);uchar *dst=tmp.scanLine(y);for(int x=0;x<w;++x){int sum=0;for(int k=-r;k<=r;++k)sum+=row[(x+k+w)%w];dst[x]=uchar(sum/(2*r+1));}}
    for(int y=0;y<h;++y){uchar *dst=out.scanLine(y);for(int x=0;x<w;++x){int sum=0;for(int k=-r;k<=r;++k)sum+=tmp.constScanLine(std::clamp(y+k,0,h-1))[x];dst[x]=uchar(sum/(2*r+1));}}
    objectSelection_=std::move(out);update();emit statusMessage(tr("Края выделения смягчены."));
}
void SphereView::applySelectionAsLayerMask(){
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size()||objectSelection_.isNull())return;
    pushUndo();extraLayers_[selectedExtraLayer_].mask=objectSelection_;revision_=nextRevision_++;refreshComposite();
    emit statusMessage(tr("Выделение применено как маска слоя."));
}
void SphereView::setSelectedLayerMaskEnabled(bool enabled){
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    pushUndo();extraLayers_[selectedExtraLayer_].maskEnabled=enabled;revision_=nextRevision_++;refreshComposite();
}
void SphereView::moveSelectionToNewLayer(){
    if(objectSelection_.isNull()||composite_.isNull())return;
    QImage cut(composite_.size(),QImage::Format_RGBA8888);cut.fill(Qt::transparent);
    QImage mask=objectSelection_.convertToFormat(QImage::Format_Grayscale8);
    for(int y=0;y<cut.height();++y){auto *dst=cut.scanLine(y);const auto *src=composite_.constScanLine(y);const auto *mr=mask.constScanLine(y);
        for(int x=0;x<cut.width();++x){int k=x*4;std::memcpy(dst+k,src+k,4);dst[k+3]=uchar(int(dst[k+3])*mr[x]/255);}}
    pushUndo();extraLayers_.push_back({tr("Копия выделения %1").arg(extraLayers_.size()+1),cut,cut,{},true,true,100});
    selectedExtraLayer_=extraLayers_.size()-1;revision_=nextRevision_++;refreshComposite();
}
void SphereView::mergeSelectedLayerDown(){
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    pushUndo();const int idx=selectedExtraLayer_;
    QImage merged=baseImage_.convertToFormat(QImage::Format_RGBA8888);
    const auto &layer=extraLayers_[idx];
    for(int y=0;y<merged.height();++y){auto *dst=merged.scanLine(y);const auto *src=layer.image.constScanLine(y);
        for(int x=0;x<merged.width();++x){int k=x*4;int a=src[k+3]*layer.opacity/100;if(layer.maskEnabled&&!layer.mask.isNull())a=a*layer.mask.constScanLine(y)[x]/255;
            int ba=dst[k+3],oa=a+(ba*(255-a)+127)/255;
            for(int ch=0;ch<3;++ch){int p=src[k+ch]*a+dst[k+ch]*ba*(255-a)/255;dst[k+ch]=oa?uchar(std::clamp(p/oa,0,255)):0;}dst[k+3]=uchar(oa);}}
    baseImage_=std::move(merged);extraLayers_.removeAt(idx);selectedExtraLayer_=-1;revision_=nextRevision_++;refreshComposite();
}
void SphereView::removeSelectedLayer() {
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    pushUndo();extraLayers_.removeAt(selectedExtraLayer_);selectedExtraLayer_=-1;revision_=nextRevision_++;refreshComposite();
}
void SphereView::refreshComposite() {
    if(baseLayerVisible_ && editLayerVisible_ && editLayerOpacity_==100) {
        SphericalRaster::recompose(composite_, baseImage_, editLayer_);
    } else {
        composite_=QImage(baseImage_.size(),QImage::Format_RGBA8888);
        composite_.fill(Qt::transparent);
        for(int y=0;y<composite_.height();++y){
            auto *dst=composite_.scanLine(y);
            const auto *base=baseImage_.constScanLine(y);
            const auto *layer=editLayer_.constScanLine(y);
            for(int x=0;x<composite_.width();++x){
                const int k=x*4;
                int ba=baseLayerVisible_?base[k+3]:0;
                int fa=editLayerVisible_?layer[k+3]*editLayerOpacity_/100:0;
                int oa=fa+(ba*(255-fa)+127)/255;
                for(int c=0;c<3;++c){
                    int premul=layer[k+c]*fa+(base[k+c]*ba*(255-fa)+127)/255;
                    dst[k+c]=oa?uchar(std::clamp((premul+oa/2)/oa,0,255)):0;
                }
                dst[k+3]=uchar(oa);
            }
        }
    }
    for(const auto &layer:extraLayers_){
        if(!layer.visible||layer.opacity<=0)continue;
        for(int y=0;y<composite_.height();++y){auto *dst=composite_.scanLine(y);const auto *src=layer.image.constScanLine(y);
            for(int x=0;x<composite_.width();++x){int k=x*4;int mask=(!layer.maskEnabled||layer.mask.isNull())?255:layer.mask.constScanLine(y)[x];int fa=src[k+3]*layer.opacity/100*mask/255;int ba=dst[k+3];int oa=fa+(ba*(255-fa)+127)/255;
                for(int ch=0;ch<3;++ch){int premul=src[k+ch]*fa+(dst[k+ch]*ba*(255-fa)+127)/255;dst[k+ch]=oa?uchar(std::clamp((premul+oa/2)/oa,0,255)):0;}dst[k+3]=uchar(oa);}}
    }
    fullTextureDirty_ = true;
    partialTextureDirty_ = {};
    setModified(revision_ != savedRevision_);
    update();
}
void SphereView::undo() {
    if (!linePoints_.isEmpty()) { linePoints_.removeLast(); update(); return; }
    if (meshCenter_) { resetMesh(); return; }
    if (undoStack_.empty() || editLayer_.isNull()) return;
    redoStack_.push_back({editLayer_,baseImage_,extraLayers_,objectSelection_,selectedExtraLayer_,revision_});
    const auto prior = undoStack_.takeLast();
    editLayer_ = prior.layer;baseImage_=prior.base;extraLayers_=prior.extraLayers;objectSelection_=prior.selection;selectedExtraLayer_=prior.selectedLayer;
    revision_ = prior.revision;
    refreshComposite();
}
void SphereView::redo() {
    resetMesh();
    if (redoStack_.empty() || editLayer_.isNull()) return;
    undoStack_.push_back({editLayer_,baseImage_,extraLayers_,objectSelection_,selectedExtraLayer_,revision_});
    const auto later = redoStack_.takeLast();
    editLayer_ = later.layer;baseImage_=later.base;extraLayers_=later.extraLayers;objectSelection_=later.selection;selectedExtraLayer_=later.selectedLayer;
    revision_ = later.revision;
    refreshComposite();
}
std::optional<SphericalAI::Patch> SphereView::prepareAiPatch() const {
    if (!hasAiSelection_) return std::nullopt;
    return SphericalAI::preparePatch(composite_, aiMask_);
}
void SphereView::clearAiSelection() {
    ++selectionRequest_;
    aiMask_ = {};
    aiMaskDirty_ = {};
    fullMaskDirty_ = true;
    hasAiSelection_ = false;
    update();
}
bool SphereView::applyAiResult(const SphericalAI::Patch &patch, const QImage &result) {
    if (!hasImage() || patch.image.isNull() || result.size() != patch.image.size())
        return false;
    pushUndo();
    const QRegion region = SphericalAI::applyPatch(editLayer_, composite_, patch,
        result.convertToFormat(QImage::Format_RGBA8888), toolStrength_);
    if (region.isEmpty()) {
        if (!undoStack_.isEmpty()) undoStack_.removeLast();
        return false;
    }
    partialTextureDirty_ += region;
    revision_ = nextRevision_++;
    setModified(revision_ != savedRevision_);
    clearAiSelection();
    update();
    return true;
}
void SphereView::smoothSeam() {
    if (!hasImage()) return;
    pushUndo();
    const int halfWidth = std::max(1, int(std::ceil(brushRadius_ * baseImage_.width() / 360.0)));
    const QRegion region = SphericalAI::smoothSeam(editLayer_, composite_, halfWidth);
    if (region.isEmpty()) {
        if (!undoStack_.isEmpty()) undoStack_.removeLast();
        emit statusMessage(tr("Шов уже совпадает — исправления не требуются."));
        return;
    }
    partialTextureDirty_ += region;
    revision_ = nextRevision_++;
    setModified(revision_ != savedRevision_);
    update();
    emit statusMessage(tr("Шов 0°/360° сглажен. Ctrl+Z — отменить."));
}
void SphereView::initializeGL() {
    initializeOpenGLFunctions();
    glClearColor(0.075f, 0.085f, 0.11f, 1.0f);
    glEnable(GL_DEPTH_TEST);
    shader_ = std::make_unique<QOpenGLShaderProgram>();
    const char *vs = R"(#version 330 core
layout(location=0) in vec3 inPosition;
layout(location=1) in vec2 inUV;
out vec2 vUV;
out vec3 vDirection;
uniform mat4 uMVP;
void main() { vUV = inUV; vDirection = inPosition; gl_Position = uMVP * vec4(inPosition, 1.0); }
)";
    const char *fs = R"(#version 330 core
in vec2 vUV;
in vec3 vDirection;
out vec4 fragColor;
uniform sampler2D uPanorama;
uniform sampler2D uMask;
uniform bool uShowMask;
uniform bool uColorPreview;
uniform bool uGrading, uGradingMasked;
uniform bool uGradient;
uniform bool uGradientLatitude;
uniform vec3 uGradientCenter;
uniform vec4 uGradientParams;
uniform bool uPanoramaCorrection;
uniform float uPanoramaCorrectionValues[28];
uniform float uGrade[17];
uniform bool uLevelPreview;
uniform bool uPoleStretchPreview;
uniform bool uProjectionPreview, uProjectionFill;
uniform int uProjectionType;
uniform vec4 uProjectionParams;
uniform float uPoleStretch;
uniform bool uPoleCylinder;
uniform bool uPoleOpening;
uniform float uPoleCylinderExtent;
uniform vec4 uLevelRotation;
uniform float uColorValues[6];
uniform bool uMesh;
uniform vec3 uMeshC, uMeshU, uMeshV;
uniform float uMeshExtent, uMeshStrength;
uniform vec2 uMeshOffsets[16];
vec3 meshDirection(vec3 d) {
    float z = dot(d,uMeshC);
    if (!uMesh || z <= 0.0) return d;
    vec2 p = vec2(dot(d,uMeshU),dot(d,uMeshV))/z/uMeshExtent;
    if (any(greaterThanEqual(abs(p),vec2(1.0)))) return d;
    vec2 g = (p+1.0)*1.5;
    ivec2 i = ivec2(floor(g)); vec2 f = fract(g);
    int k = i.y*4+i.x;
    vec2 off = mix(mix(uMeshOffsets[k],uMeshOffsets[k+1],f.x),mix(uMeshOffsets[k+4],uMeshOffsets[k+5],f.x),f.y);
    p += off*uMeshStrength;
    return normalize(uMeshC+uMeshExtent*(p.x*uMeshU+p.y*uMeshV));
}
uniform bool uShowCursor;
uniform vec3 uCursorDirection;
uniform float uCursorRadius;
uniform float uCursorPixelAngle;
const float PI = 3.14159265358979323846;
void main() {
    vec3 d = normalize(vDirection);
    vec3 sampleD = meshDirection(d);
    if(uLevelPreview){vec3 q=uLevelRotation.xyz;sampleD=normalize(sampleD+2.0*cross(q,cross(q,sampleD)+uLevelRotation.w*sampleD));}
    float u = 0.5 + atan(sampleD.x, -sampleD.z) / (2.0 * PI);
    // OpenGL treats the first row of QImage as the bottom texture row (v=0).
    float v = 0.5 - asin(clamp(sampleD.y, -1.0, 1.0)) / PI;
    if(uPoleStretchPreview){if(uPoleCylinder){float d=uPoleStretch>=0.0?v:1.0-v; if(d<uPoleCylinderExtent){float t=d/uPoleCylinderExtent;float q=t+(uPoleOpening?-0.98:2.0)*abs(uPoleStretch)*t*(1.0-t)*(1.0-t);v=uPoleStretch>=0.0?q*uPoleCylinderExtent:1.0-q*uPoleCylinderExtent;}}else v+=uPoleStretch;if(v<0.0 || v>1.0){fragColor=vec4(0.12,0.12,0.12,1);return;}}
    if(uProjectionPreview){
        float lat=(0.5-v)*180.0;
        float limit=lat>=0.0?uProjectionParams.x:uProjectionParams.y;
        if(abs(lat)>limit && !uProjectionFill){fragColor=vec4(0.12,0.12,0.12,1);return;}
        float a=min(abs(lat),limit);
        float t=uProjectionType==0?tan(a*PI/180.0)/tan(limit*PI/180.0):a/limit;
        if(uProjectionType==2)t=pow(t,uProjectionParams.w);
        v=lat>=0.0?uProjectionParams.z*(1.0-t):uProjectionParams.z+(1.0-uProjectionParams.z)*t;
    }
    fragColor = texture(uPanorama, vec2(u, v));
    if(uGradient){
        float angle=acos(clamp(dot(normalize(d),normalize(uGradientCenter)),-1.0,1.0))/PI;
        float coord=uGradientLatitude ? (1.0-d.y)*0.5 : angle;
        float mask=1.0-smoothstep(uGradientParams.x,uGradientParams.y,coord);
        vec3 rgb=fragColor.rgb;
        rgb+=vec3(uGradientParams.w*0.20,0.0,-uGradientParams.w*0.20);
        rgb+=(rgb-0.5)*uGradientParams.z*mask;
        fragColor.rgb=clamp(mix(fragColor.rgb,rgb,mask),0.0,1.0);
    }
    if(uPanoramaCorrection){
        vec3 rgb=fragColor.rgb;
        float sector=fract(u)*16.0;
        int si=int(floor(sector));
        float illum=mix(uPanoramaCorrectionValues[3+si],uPanoramaCorrectionValues[3+((si+1)%16)],fract(sector));
        vec3 corrected=rgb*vec3(uPanoramaCorrectionValues[0],uPanoramaCorrectionValues[1],uPanoramaCorrectionValues[2])*illum;
        float edge=max(0.0,1.0-min(u,1.0-u)/max(0.0001,uPanoramaCorrectionValues[19]));
        corrected+=vec3(uPanoramaCorrectionValues[20],uPanoramaCorrectionValues[21],uPanoramaCorrectionValues[22])*edge;
        fragColor.rgb=clamp(corrected,0.0,1.0);
    }
    if(uGrading){
        vec3 rgb=fragColor.rgb;
        vec3 z=pow(clamp((rgb-uGrade[0])/max(0.004,uGrade[1]-uGrade[0]),0.0,1.0),vec3(1.0/uGrade[2]));
        float l=dot(z,vec3(0.2126,0.7152,0.0722));
        z=(z-l)*(1.0+uGrade[5])+l;
        z=(z-0.5)*(1.0+uGrade[4])+0.5+uGrade[3]*0.25;
        z+=vec3(uGrade[7],uGrade[8],uGrade[9])*0.2+uGrade[6]*0.12*vec3(1,0,-1);
        z+=uGrade[10]*0.35*(1.0-l)*(1.0-l)+uGrade[11]*0.35*l*l;
        float centerLum=dot(rgb,vec3(0.2126,0.7152,0.0722));
        float localLum=0.25*(dot(texture(uPanorama,vec2(u+1.0/2048.0,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u-1.0/2048.0,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v+1.0/1024.0)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v-1.0/1024.0)).rgb,vec3(0.2126,0.7152,0.0722)));
        float fineDetail=centerLum-localLum;
        float dehaze=clamp(uGrade[14],-1.0,1.0);
        float dehazeLum=dot(z,vec3(0.2126,0.7152,0.0722));
        z+=(z-0.5)*dehaze*0.55-vec3(fineDetail*dehaze*0.35);
        z=mix(vec3(dehazeLum),z,clamp(1.0+dehaze*0.22,0.0,1.35));
        z+=vec3(fineDetail*uGrade[15]*2.2);
        z+=(rgb-vec3(centerLum))*uGrade[16]*0.32+vec3(fineDetail*uGrade[16]*1.4);
        float hdr=clamp(uGrade[12],0.0,1.0);
        float hdrLum=dot(z,vec3(0.2126,0.7152,0.0722));
        float compressed=hdrLum/(1.0+hdr*hdrLum*1.5);
        z=mix(z,z*(compressed/max(0.001,hdrLum))+vec3(hdr*0.06),hdr);
        vec2 px=vec2(1.0/2048.0,1.0/1024.0);
        float local=0.25*(dot(texture(uPanorama,vec2(u+px.x,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u-px.x,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v+px.y)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v-px.y)).rgb,vec3(0.2126,0.7152,0.0722)));
        z+=vec3((dot(rgb,vec3(0.2126,0.7152,0.0722))-local)*uGrade[13]*2.0);
        fragColor.rgb=mix(rgb,clamp(z,0.0,1.0),uGradingMasked?texture(uMask,vec2(u,v)).r:1.0);
    }
    if (uColorPreview) {
        vec3 rgb=fragColor.rgb;
        float lum=dot(rgb,vec3(0.2126,0.7152,0.0722));
        float tone=uColorValues[0]*0.25+uColorValues[4]*0.35*(1.0-lum)*(1.0-lum)+uColorValues[5]*0.35*lum*lum;
        vec3 z=(rgb-lum)*(1.0+uColorValues[2])+lum;
        z=(z-0.5)*(1.0+uColorValues[1])+0.5+tone;
        z+=uColorValues[3]*0.12*vec3(1,0,-1);
        fragColor.rgb=mix(rgb,clamp(z,0.0,1.0),texture(uMask,vec2(u,v)).r);
    }
    if (uShowMask) {
        float selected = texture(uMask, vec2(u, v)).r;
        fragColor.rgb = mix(fragColor.rgb, vec3(0.12, 0.65, 1.0), selected * 0.45);
    }
    if (uShowCursor) {
        // Same great-circle angular distance as the actual spherical brush.
        // The contour therefore wraps across 0/360 degrees and both poles.
        float angle = acos(clamp(dot(d, normalize(uCursorDirection)), -1.0, 1.0));
        float offset = abs(angle - uCursorRadius);
        float ringShadow = 1.0 - smoothstep(uCursorPixelAngle * 1.4,
                                             uCursorPixelAngle * 2.7, offset);
        float ring = 1.0 - smoothstep(uCursorPixelAngle * 0.45,
                                       uCursorPixelAngle * 1.4, offset);
        float inside = 1.0 - smoothstep(uCursorRadius - uCursorPixelAngle * 2.0,
                                         uCursorRadius, angle);
        fragColor.rgb = mix(fragColor.rgb, vec3(0.05, 0.32, 0.45), inside * 0.12);
        fragColor.rgb = mix(fragColor.rgb, vec3(0.02, 0.04, 0.08), ringShadow * 0.86);
        fragColor.rgb = mix(fragColor.rgb, vec3(0.15, 0.94, 1.0), ring * 0.94);
    }
}
)";
    if (!shader_->addShaderFromSourceCode(QOpenGLShader::Vertex, vs) ||
        !shader_->addShaderFromSourceCode(QOpenGLShader::Fragment, fs) ||
        !shader_->link()) {
        qFatal("Cannot initialize panorama OpenGL shader");
    }
    std::vector<float> vertices;
    std::vector<unsigned int> indices;
    constexpr int slices = 256, stacks = 128;
    for (int y = 0; y <= stacks; ++y) {
        const float v = float(y) / stacks;
        const float latitude = (0.5f - v) * PI;
        for (int x = 0; x <= slices; ++x) {
            const float u = float(x) / slices;
            const QVector3D d = sphereDir((u * 2.0f - 1.0f) * PI, latitude);
            // QImage rows are top-first; GL sees row 0 at texture coordinate v=0.
            vertices.insert(vertices.end(), {d.x(), d.y(), d.z(), u, v});
        }
    }
    for (int y = 0; y < stacks; ++y) for (int x = 0; x < slices; ++x) {
        const unsigned a = y * (slices + 1) + x;
        const unsigned b = a + slices + 1;
        indices.insert(indices.end(), {a, b, a + 1, a + 1, b, b + 1});
    }
    indexCount_ = GLsizei(indices.size());
    vertexArray_.create();
    vertexArray_.bind();
    vertexBuffer_.create();
    vertexBuffer_.bind();
    vertexBuffer_.allocate(vertices.data(), int(vertices.size() * sizeof(float)));
    indexBuffer_.create();
    indexBuffer_.bind();
    indexBuffer_.allocate(indices.data(), int(indices.size() * sizeof(unsigned int)));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          reinterpret_cast<const void*>(3 * sizeof(float)));
    vertexArray_.release();
    vertexBuffer_.release();
    indexBuffer_.release();
    glGenTextures(1, &texture_);
    glGenTextures(1, &maskTexture_);
    fullTextureDirty_ = true;
    fullMaskDirty_ = true;
}
void SphereView::resizeGL(int, int) {}
void SphereView::uploadTexture() {
    if ((!fullTextureDirty_ && partialTextureDirty_.isEmpty()) || !texture_ || composite_.isNull()) return;
    glBindTexture(GL_TEXTURE_2D, texture_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (fullTextureDirty_) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, composite_.width(), composite_.height(),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, composite_.constBits());
    } else {
        // Upload edited rows/rectangles only, instead of the entire 8K/16K image.
        glPixelStorei(GL_UNPACK_ROW_LENGTH, composite_.width());
        for (const QRect &rect : partialTextureDirty_) {
            glPixelStorei(GL_UNPACK_SKIP_ROWS, rect.y());
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, rect.x());
            glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x(), rect.y(), rect.width(), rect.height(),
                            GL_RGBA, GL_UNSIGNED_BYTE, composite_.constBits());
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    fullTextureDirty_ = false;
    partialTextureDirty_ = {};
}
void SphereView::uploadMaskTexture() {
    if (aiMask_.isNull() || !maskTexture_ ||
        (!fullMaskDirty_ && aiMaskDirty_.isEmpty())) return;
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, maskTexture_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, aiMask_.bytesPerLine());
    if (fullMaskDirty_) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, aiMask_.width(), aiMask_.height(),
                     0, GL_RED, GL_UNSIGNED_BYTE, aiMask_.constBits());
    } else {
        for (const QRect &rect : aiMaskDirty_) {
            glPixelStorei(GL_UNPACK_SKIP_ROWS, rect.y());
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, rect.x());
            glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x(), rect.y(), rect.width(), rect.height(),
                            GL_RED, GL_UNSIGNED_BYTE, aiMask_.constBits());
        }
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    fullMaskDirty_ = false;
    aiMaskDirty_ = {};
    glActiveTexture(GL_TEXTURE0);
}
void SphereView::paintGL() {
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (!shader_ || composite_.isNull()) return;
    uploadTexture();
    uploadMaskTexture();
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
    QMatrix4x4 projection;
    projection.perspective(fov_, float(width()) / std::max(1, height()), 0.01f, 10.0f);
    QMatrix4x4 view;
    view.rotate(-pitch_, 1, 0, 0);
    view.rotate(-yaw_, 0, 1, 0);
    shader_->bind();
    shader_->setUniformValue("uMVP", projection * view);
    shader_->setUniformValue("uPanorama", 0);
    shader_->setUniformValue("uMesh", mode_ == Mode::MeshWarp && meshCenter_.has_value());
    if (meshCenter_) {
        shader_->setUniformValue("uMeshC", *meshCenter_);
        shader_->setUniformValue("uMeshU", meshU_);
        shader_->setUniformValue("uMeshV", meshV_);
        shader_->setUniformValue("uMeshExtent", meshExtent_);
        shader_->setUniformValue("uMeshStrength", float(toolStrength_));
        shader_->setUniformValueArray("uMeshOffsets", meshOffsets_.constData(), 16);
    }
    shader_->setUniformValue("uMask", 1);
    shader_->setUniformValue("uColorPreview",colorPreview_);
    shader_->setUniformValue("uGrading",gradingPreview_);
    shader_->setUniformValue("uPanoramaCorrection",panoramaCorrectionPreview_);
    shader_->setUniformValue("uGradient",gradientPreview_);
    shader_->setUniformValue("uGradientLatitude",gradientLatitude_);
    shader_->setUniformValue("uGradientCenter",gradientCenter_);
    shader_->setUniformValue("uGradientParams",QVector4D(gradientInner_,gradientOuter_,gradientStrength_,gradientWarmth_));
    shader_->setUniformValueArray("uPanoramaCorrectionValues",panoramaCorrection_,28,1);
    shader_->setUniformValue("uGradingMasked",gradingMasked_);
    shader_->setUniformValueArray("uGrade",grading_,17,1);
    shader_->setUniformValue("uLevelPreview",levelPreview_);
    shader_->setUniformValue("uProjectionPreview",projectionPreview_);
    shader_->setUniformValue("uProjectionFill",projectionFill_);
    shader_->setUniformValue("uProjectionType",projectionType_);
    shader_->setUniformValue("uProjectionParams",QVector4D(projectionTop_,projectionBottom_,projectionHorizon_,projectionCurve_));
    shader_->setUniformValue("uPoleStretchPreview",poleStretchPreview_);
    shader_->setUniformValue("uPoleStretch",poleStretch_);
    shader_->setUniformValue("uPoleCylinder",poleCylinder_);
    shader_->setUniformValue("uPoleOpening",poleOpening_);
    shader_->setUniformValue("uPoleCylinderExtent",poleCylinderExtent_);
    shader_->setUniformValue("uLevelRotation",QVector4D(levelRotation_.x(),levelRotation_.y(),levelRotation_.z(),levelRotation_.scalar()));
    shader_->setUniformValueArray("uColorValues",colorValues_,6,1);
    shader_->setUniformValue("uShowMask", hasAiSelection_ && !aiMask_.isNull());
    shader_->setUniformValue("uShowCursor", cursorInside_ && mode_ != Mode::Navigate &&
                                           !dragging_ && !composite_.isNull());
    shader_->setUniformValue("uCursorDirection", cursorDirection_);
    shader_->setUniformValue("uCursorRadius", float(brushRadius_) * rad);
    shader_->setUniformValue("uCursorPixelAngle", std::max(0.0002f,
        fov_ * rad / float(std::max(1, height()))));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, maskTexture_);
    glActiveTexture(GL_TEXTURE0);
    vertexArray_.bind();
    glDrawElements(GL_TRIANGLES, indexCount_, GL_UNSIGNED_INT, nullptr);
    vertexArray_.release();
    shader_->release();
    if(levelPreview_){QPainter p(this);p.setPen(QPen(Qt::yellow,1,Qt::DashLine));p.drawLine(0,height()/2,width(),height()/2);}
    if(sphericalWarpDragging_){
        QPainter p(this);p.setRenderHint(QPainter::Antialiasing);
        auto projectPoint=[&](const QVector3D &d)->std::optional<QPointF>{
            const QVector4D q=projection*view*QVector4D(d,1);
            if(q.w()<=0.001f)return {};
            return QPointF((q.x()/q.w()+1.0f)*width()/2.0f,(1.0f-q.y()/q.w())*height()/2.0f);
        };
        const auto a=projectPoint(sphericalWarpStart_),b=projectPoint(sphericalWarpEnd_);
        p.setPen(QPen(QColor(40,210,255),2,Qt::DashLine));
        if(a&&b){p.drawLine(*a,*b);p.setBrush(QColor(40,210,255,55));p.drawEllipse(*a,6,6);p.setBrush(QColor(40,210,255,150));p.drawEllipse(*b,5,5);}
        if(b){p.setPen(QPen(QColor(40,210,255),1));p.setBrush(Qt::NoBrush);p.drawEllipse(*b,brushRadius_*height()/std::max(1.0f,fov_),brushRadius_*height()/std::max(1.0f,fov_));}
    }

    if (diagnosticDocument_==documentId_ && diagnosticRevision_==revision_ && !diagnosticMarks_.isEmpty()) {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        for(const auto &m:diagnosticMarks_){
            auto p=projection*view*QVector4D(m.direction,1);
            if(p.w()<=0.001f)continue;
            QPointF pos((p.x()/p.w()+1)*width()/2,(1-p.y()/p.w())*height()/2);
            if(!rect().adjusted(-20,-20,20,20).contains(pos.toPoint()))continue;
            painter.setPen(QPen(m.color,2));
            QColor fill=m.color;fill.setAlpha(65);painter.setBrush(fill);
            painter.drawEllipse(pos,13,13);
            painter.drawText(pos+QPointF(17,-8),m.label);
        }
    }
    if (mode_ == Mode::MeshWarp && meshCenter_) {
        QPainter painter(this); painter.setPen(QPen(Qt::cyan, 1));
        QPointF pts[16]; bool visible[16];
        for(int i=0;i<16;++i) {
            QVector2D p(-1.f+2.f*(i%4)/3.f,-1.f+2.f*(i/4)/3.f);
            p -= meshOffsets_[i]*float(toolStrength_);
            QVector4D q=projection*view*QVector4D((*meshCenter_+meshExtent_*(p.x()*meshU_+p.y()*meshV_)).normalized(),1);
            visible[i]=q.w()>0; if(visible[i]) pts[i]=QPointF((q.x()/q.w()+1)*width()/2,(1-q.y()/q.w())*height()/2);
        }
        for(int i=0;i<16;++i) if(visible[i]) {
            if(i%4<3 && visible[i+1]) painter.drawLine(pts[i],pts[i+1]);
            if(i/4<3 && visible[i+4]) painter.drawLine(pts[i],pts[i+4]);
            const bool fixedCorner=i==0||i==3||i==12||i==15;
            painter.setPen(QPen(fixedCorner?QColor(130,150,160):QColor(40,220,255),1));
            painter.setBrush(i==meshDrag_?QColor(255,190,40):fixedCorner?QColor(70,80,90):QColor(20,150,190));
            painter.drawEllipse(pts[i],fixedCorner?3:6,fixedCorner?3:6);
        }
    }
    if (mode_ == Mode::Straighten && !linePoints_.isEmpty()) {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        auto project=[&](const QVector3D &d)->std::optional<QPointF>{
            auto p=projection*view*QVector4D(d,1);
            if(p.w()<=0.001f) return {};
            return QPointF((p.x()/p.w()+1)*width()/2,(1-p.y()/p.w())*height()/2);
        };
        painter.setPen(QPen(Qt::yellow,2));
        std::optional<QPointF> prev;
        for(const auto &d:linePoints_) {
            auto p=project(d); if(p){painter.drawEllipse(*p,4,4);if(prev)painter.drawLine(*prev,*p);} prev=p;
        }
        auto a=project(linePoints_.front()), b=project(linePoints_.back());
        painter.setPen(QPen(Qt::cyan,2,Qt::DashLine)); if(a&&b)painter.drawLine(*a,*b);
    }
    if(mode_==Mode::ObjectSelect && selectedExtraLayer_>=0){
        const auto &layer=extraLayers_[selectedExtraLayer_];QRect bounds;bool found=false;
        for(int y=0;y<layer.image.height();y+=2){const auto *row=layer.image.constScanLine(y);for(int x=0;x<layer.image.width();x+=2)if(row[x*4+3]>8){if(!found){bounds=QRect(x,y,1,1);found=true;}else bounds|=QRect(x,y,1,1);}}
        if(found){QPainter painter(this);painter.setRenderHint(QPainter::Antialiasing);painter.setPen(QPen(QColor(40,190,255),1.5,Qt::DashLine));
            QMatrix4x4 pr;pr.perspective(fov_,float(width())/std::max(1,height()),0.01f,10.f);QMatrix4x4 vw;vw.rotate(-pitch_,1,0,0);vw.rotate(-yaw_,0,1,0);
            auto project=[&](QPointF uv){float lon=(float(uv.x())/layer.image.width()-0.5f)*2.f*float(3.14159265358979323846);float lat=(0.5f-float(uv.y())/layer.image.height())*float(3.14159265358979323846);QVector3D d(std::cos(lat)*std::sin(lon),std::sin(lat),-std::cos(lat)*std::cos(lon));QVector4D q=pr*vw*QVector4D(d,1);return q.w()>0?QPointF((q.x()/q.w()+1)*width()/2,(1-q.y()/q.w())*height()/2):QPointF(-10000,-10000);};
            QPointF p[8]={{double(bounds.left()),double(bounds.top())},{double(bounds.center().x()),double(bounds.top())},{double(bounds.right()),double(bounds.top())},{double(bounds.right()),double(bounds.center().y())},{double(bounds.right()),double(bounds.bottom())},{double(bounds.center().x()),double(bounds.bottom())},{double(bounds.left()),double(bounds.bottom())},{double(bounds.left()),double(bounds.center().y())}};
            QPolygonF poly;for(auto &v:p)poly<<project(v);painter.drawPolygon(poly);painter.setBrush(Qt::white);for(auto &v:poly)painter.drawRect(QRectF(v.x()-4,v.y()-4,8,8));
        }
    }
    if(mode_==Mode::ObjectSelect && !objectSelection_.isNull()){
        QPainter painter(this);painter.setPen(QPen(QColor(255,210,40,210),1));
        const int step=std::max(1,objectSelection_.width()/700);
        for(int y=0;y<objectSelection_.height();y+=step){const uchar *row=objectSelection_.constScanLine(y);
            for(int x=0;x<objectSelection_.width();x+=step)if(row[x]){
                const float lon=(float(x)/objectSelection_.width()-0.5f)*2.f*float(3.14159265358979323846);
                const float lat=(0.5f-float(y)/objectSelection_.height())*float(3.14159265358979323846);
                QVector3D d(std::cos(lat)*std::sin(lon),std::sin(lat),-std::cos(lat)*std::cos(lon));
                QMatrix4x4 pr;pr.perspective(fov_,float(width())/std::max(1,height()),0.01f,10.f);QMatrix4x4 vw;vw.rotate(-pitch_,1,0,0);vw.rotate(-yaw_,0,1,0);
                const QVector4D p=pr*vw*QVector4D(d,1);if(p.w()>0)painter.drawPoint(QPointF((p.x()/p.w()+1)*width()/2,(1-p.y()/p.w())*height()/2));
            }
        }
    }
    if (mode_ == Mode::RoundObject && roundCenter_) {
        QPainter painter(this);
        painter.setPen(QPen(Qt::cyan, 2));
        const auto mark = [&](const QVector3D &d) {
            const QVector4D p = projection * view * QVector4D(d, 1);
            if (p.w() > 0) painter.drawEllipse(QPointF((p.x()/p.w()+1)*width()/2, (1-p.y()/p.w())*height()/2), 4, 4);
        };
        mark(*roundCenter_); for (const auto &d : roundContour_) mark(d);
    }
}
QVector3D SphereView::directionFromScreen(const QPointF &pos) const {
    // Use the same projection and camera matrices for painting and rendering.
    QMatrix4x4 projection;
    projection.perspective(fov_, float(width()) / std::max(1, height()), 0.01f, 10.0f);
    QMatrix4x4 view;
    view.rotate(-pitch_, 1, 0, 0);
    view.rotate(-yaw_, 0, 1, 0);
    bool invertible = false;
    const QMatrix4x4 inverse = (projection * view).inverted(&invertible);
    if (!invertible) return QVector3D(0, 0, -1);
    const float nx = 2.0f * float(pos.x()) / std::max(1, width()) - 1.0f;
    const float ny = 1.0f - 2.0f * float(pos.y()) / std::max(1, height());
    const QVector4D nearPoint = inverse * QVector4D(nx, ny, -1.0f, 1.0f);
    const QVector4D farPoint = inverse * QVector4D(nx, ny, 1.0f, 1.0f);
    return (farPoint.toVector3DAffine() - nearPoint.toVector3DAffine()).normalized();
}
void SphereView::paintAt(const QVector3D &direction) {
    if (editLayer_.isNull()) return;
    if (mode_ == Mode::AiSharpen || mode_ == Mode::AiInpaint) {
        if (aiMask_.isNull()) {
            aiMask_ = QImage(baseImage_.size(), QImage::Format_Grayscale8);
            aiMask_.fill(0);
            fullMaskDirty_ = true;
        }
        const QRegion region = SphericalAI::paintMask(aiMask_, direction, brushRadius_);
        if (!region.isEmpty()) {
            aiMaskDirty_ += region;
            hasAiSelection_ = true;
            update();
        }
        return;
    }
    if (mode_ == Mode::Smudge || mode_ == Mode::Push ||
        mode_ == Mode::Bloat || mode_ == Mode::Pinch ||
        mode_ == Mode::SphericalStretch || mode_ == Mode::SphericalCompress) {
        SphericalLiquify::Tool tool = SphericalLiquify::Tool::Smudge;
        if (mode_ == Mode::Push) tool = SphericalLiquify::Tool::Push;
        if (mode_ == Mode::Bloat) tool = SphericalLiquify::Tool::Bloat;
        if (mode_ == Mode::Pinch) tool = SphericalLiquify::Tool::Pinch;
        if (mode_ == Mode::SphericalStretch) tool = SphericalLiquify::Tool::Stretch;
        if (mode_ == Mode::SphericalCompress) tool = SphericalLiquify::Tool::Compress;
        const QVector3D previous = lastStroke_.value_or(direction);
        const QRegion region = SphericalLiquify::apply(editLayer_, composite_,
            composite_, direction, previous, brushRadius_, toolStrength_, tool);
        if (region.isEmpty()) return;
        partialTextureDirty_ += region;
        if (!strokeHasChanged_) {
            strokeHasChanged_ = true;
            revision_ = nextRevision_++;
        }
        setModified(revision_ != savedRevision_);
        update();
        return;
    }
    SphericalRaster::Tool tool = SphericalRaster::Tool::Brush;
    if (mode_ == Mode::Eraser) tool = SphericalRaster::Tool::Eraser;
    if (mode_ == Mode::CloneStamp) tool = SphericalRaster::Tool::CloneStamp;
    const QImage *sampleImage = tool == SphericalRaster::Tool::CloneStamp ? &cloneSnapshot_ : nullptr;
    const QRegion region = SphericalRaster::applyDab(editLayer_, composite_, baseImage_, sampleImage,
        direction, brushRadius_, tool, brushColor_, cloneRotation_);
    if (region.isEmpty()) return;
    partialTextureDirty_ += region;
    if (!strokeHasChanged_) {
        strokeHasChanged_ = true;
        revision_ = nextRevision_++;
    }
    setModified(revision_ != savedRevision_);
    update();
}
void SphereView::strokeBetween(const QVector3D &a, const QVector3D &b) {
    const float angle = std::acos(clampf(QVector3D::dotProduct(a, b), -1, 1));
    const float spacing = std::max(0.001f, float(brushRadius_) * rad * 0.4f);
    const int steps = std::clamp(int(std::ceil(angle / spacing)), 1, 4096);
    for (int i = 1; i <= steps; ++i) {
        const float t = float(i) / steps;
        // Normalized interpolation is accurate for short mouse-move segments.
        if (mode_ == Mode::Smudge || mode_ == Mode::Push ||
            mode_ == Mode::SphericalStretch || mode_ == Mode::SphericalCompress) {
            const float prevT = float(i - 1) / steps;
            lastStroke_ = ((1 - prevT) * a + prevT * b).normalized();
        }
        paintAt(((1 - t) * a + t * b).normalized());
    }
}
void SphereView::mousePressEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton && event->button() != Qt::RightButton) return;
    cursorInside_ = true;
    cursorDirection_ = directionFromScreen(event->position());
    lastMouse_ = event->pos();
    if(architecturePicking_ && event->button()==Qt::LeftButton && hasImage()){
        architectureGuidePoints_.append(cursorDirection_);
        if(architectureGuidePoints_.size()>=2){
            architecturePicking_=false;
            emit architectureGuidePointPicked();
        }else emit statusMessage(tr("Первая точка вертикали выбрана. Укажите вторую точку на той же линии."));
        update();
        event->accept();
        return;
    }
    if(gradientPicking_ && event->button()==Qt::LeftButton && hasImage()){
        gradientCenter_=cursorDirection_;
        gradientPicking_=false;
        emit gradientCenterPicked();
        update();
        event->accept();
        return;
    }
    if(levelPreview_ && event->button()==Qt::LeftButton){
        levelDragging_=true;levelAnchor_=cursorDirection_;event->accept();return;
    }
    if(mode_==Mode::ObjectSelect && selectedExtraLayer_>=0 && event->button()==Qt::LeftButton && hasImage()){
        auto &layer=extraLayers_[selectedExtraLayer_];
        QRect bounds;bool found=false;
        for(int y=0;y<layer.image.height();++y){const auto *row=layer.image.constScanLine(y);for(int x=0;x<layer.image.width();++x)if(row[x*4+3]>8){if(!found){bounds=QRect(x,y,1,1);found=true;}else bounds|=QRect(x,y,1,1);}}
        if(found){
            QRectF r(bounds);const QPointF uv=sphereUv(cursorDirection_);const QPointF p(uv.x()*layer.image.width(),uv.y()*layer.image.height());
            const QPointF pts[8]={{r.left(),r.top()},{r.center().x(),r.top()},{r.right(),r.top()},{r.right(),r.center().y()},{r.right(),r.bottom()},{r.center().x(),r.bottom()},{r.left(),r.bottom()},{r.left(),r.center().y()}};
            for(int k=0;k<8;++k)if(QLineF(p,pts[k]).length()<std::max(12.0,brushRadius_*layer.image.height()/180.0)){pushUndo();layerTransformDragging_=true;layerTransformHandle_=k;layerTransformStartUv_=p;layerTransformStartRect_=r;event->accept();return;}
        }
    }
    if(mode_==Mode::ObjectSelect && event->button()==Qt::LeftButton && hasImage()){
        if(selectedExtraLayer_>=0){objectDragging_=true;objectLastUv_=sphereUv(cursorDirection_);}
        else {objectSelecting_=true;if(objectSelection_.size()!=composite_.size()){objectSelection_=QImage(composite_.size(),QImage::Format_Grayscale8);objectSelection_.fill(0);}
            const auto uv=sphereUv(cursorDirection_);const int cx=int(uv.x()*objectSelection_.width()),cy=int(uv.y()*objectSelection_.height());
            const int radius=std::max(2,int(brushRadius_*objectSelection_.height()/180.0));
            for(int y=std::max(0,cy-radius);y<std::min(objectSelection_.height(),cy+radius+1);++y){auto *row=objectSelection_.scanLine(y);for(int x=0;x<objectSelection_.width();++x){int dx=std::abs(x-cx);dx=std::min(dx,objectSelection_.width()-dx);if(dx*dx+(y-cy)*(y-cy)<=radius*radius)row[x]=255;}}
        }
        event->accept();update();return;
    }
    if(mode_==Mode::SmartSelect && event->button()==Qt::LeftButton && hasImage()){
        smartSelect(cursorDirection_,event->modifiers() & Qt::AltModifier ? -1 : event->modifiers() & Qt::ShiftModifier ? 1 : 0);
        event->accept();return;
    }
    if (mode_ == Mode::SphericalWarp && event->button()==Qt::LeftButton && hasImage()) {
        sphericalWarpStart_=cursorDirection_;
        sphericalWarpEnd_=cursorDirection_;
        sphericalWarpDragging_=true;
        event->accept();update();return;
    }
    if (mode_ == Mode::Straighten && event->button()==Qt::LeftButton && hasImage()) {
        if (linePoints_.size()<128) linePoints_.append(cursorDirection_);
        update(); event->accept(); return;
    }
    if (mode_ == Mode::MeshWarp && event->button()==Qt::LeftButton && hasImage()) {
        if (!meshCenter_) {
            meshCenter_=cursorDirection_;
            meshU_=QVector3D::crossProduct(std::abs(cursorDirection_.y())<0.9f?QVector3D(0,1,0):QVector3D(1,0,0),cursorDirection_).normalized();
            meshV_=QVector3D::crossProduct(cursorDirection_,meshU_).normalized();
            meshExtent_=std::tan(float(brushRadius_)*rad);
            meshOffsets_.fill(QVector2D(),16);
        } else {
            // Pick the closest visible control point in screen space. All
            // non-corner nodes are editable; fixed corners keep the patch stable.
            QMatrix4x4 projection;
            projection.perspective(fov_, float(width())/std::max(1,height()), 0.01f, 10.0f);
            QMatrix4x4 view;
            view.rotate(-pitch_,1,0,0); view.rotate(-yaw_,0,1,0);
            float bestDistance=20.0f;
            for(int i=0;i<16;++i) {
                if(i==0||i==3||i==12||i==15) continue;
                QVector2D node(-1.f+2.f*(i%4)/3.f,-1.f+2.f*(i/4)/3.f);
                node-=meshOffsets_[i]*float(toolStrength_);
                const QVector3D dir=(*meshCenter_+meshExtent_*(node.x()*meshU_+node.y()*meshV_)).normalized();
                const QVector4D q=projection*view*QVector4D(dir,1);
                if(q.w()<=0.001f)continue;
                const QPointF screen((q.x()/q.w()+1)*width()/2.0,(1-q.y()/q.w())*height()/2.0);
                const float distance=float(QLineF(screen,event->position()).length());
                if(distance<bestDistance){bestDistance=distance;meshDrag_=i;}
            }
            meshDragging_=meshDrag_>=0;
        }
        update(); event->accept(); return;
    }
    if (mode_ == Mode::RoundObject && event->button() == Qt::LeftButton && hasImage()) {
        if (!roundCenter_) roundCenter_ = cursorDirection_;
        else roundContour_.append(cursorDirection_);
        update(); event->accept(); return;
    }
    if (event->button() == Qt::LeftButton && mode_ == Mode::CloneStamp &&
        (event->modifiers() & Qt::ControlModifier) && hasImage()) {
        cloneSource_ = directionFromScreen(event->position());
        emit statusMessage(tr("Источник штампа выбран. Проведите левой кнопкой, чтобы скопировать на сферу."));
    } else if (mode_ != Mode::Navigate && event->button() == Qt::LeftButton && hasImage()) {
        if (mode_ == Mode::CloneStamp && !cloneSource_) {
            emit statusMessage(tr("Сначала выберите источник: Ctrl + щелчок левой кнопкой."));
            event->accept();
            return;
        }
        strokeHasChanged_ = false;
        if (mode_ != Mode::AiSharpen && mode_ != Mode::AiInpaint)
            pushUndo();
        painting_ = true;
        lastStroke_ = directionFromScreen(event->position());
        if (mode_ == Mode::CloneStamp) {
            cloneSnapshot_ = composite_;
            cloneRotation_ = QQuaternion::rotationTo(*lastStroke_, *cloneSource_);
        }
        if (mode_ != Mode::Smudge && mode_ != Mode::Push &&
            mode_ != Mode::SphericalStretch && mode_ != Mode::SphericalCompress)
            paintAt(*lastStroke_);
    } else dragging_ = true;
    event->accept();
}
void SphereView::mouseMoveEvent(QMouseEvent *event) {
    cursorInside_ = rect().contains(event->pos());
    if(levelPreview_ && levelDragging_ && (event->buttons() & Qt::LeftButton)){
        const auto next=directionFromScreen(event->position());
        QQuaternion delta;
        if(event->modifiers() & Qt::ShiftModifier){
            const QPointF center(width()/2.0,height()/2.0);
            const QPointF a=QPointF(lastMouse_)-center,b=event->position()-center;
            if(a.manhattanLength()>5 && b.manhattanLength()>5){
                float angle=float((std::atan2(b.y(),b.x())-std::atan2(a.y(),a.x()))/rad);
                delta=QQuaternion::fromAxisAndAngle(directionFromScreen(center),-angle);
            }
        }else delta=QQuaternion::rotationTo(next,levelAnchor_);
        levelRotation_=(levelRotation_*delta).normalized();levelAnchor_=next;lastMouse_=event->pos();
        levelRotationChanged();update();event->accept();return;
    }
    if(layerTransformDragging_ && selectedExtraLayer_>=0 && (event->buttons()&Qt::LeftButton)){
        const QPointF uv=sphereUv(directionFromScreen(event->position()));
        const QPointF p(uv.x()*baseImage_.width(),uv.y()*baseImage_.height());
        QRectF r=layerTransformStartRect_;const QPointF delta=p-layerTransformStartUv_;
        switch(layerTransformHandle_){
        case 0:r.setTopLeft(r.topLeft()+delta);break;case 1:r.setTop(r.top()+delta.y());break;case 2:r.setTopRight(r.topRight()+delta);break;
        case 3:r.setRight(r.right()+delta.x());break;case 4:r.setBottomRight(r.bottomRight()+delta);break;case 5:r.setBottom(r.bottom()+delta.y());break;
        case 6:r.setBottomLeft(r.bottomLeft()+delta);break;case 7:r.setLeft(r.left()+delta.x());break;}
        r.setWidth(std::max(4.0,r.width()));r.setHeight(std::max(4.0,r.height()));
        auto &layer=extraLayers_[selectedExtraLayer_];QImage scaled(baseImage_.size(),QImage::Format_RGBA8888);scaled.fill(Qt::transparent);
        QPainter painter(&scaled);painter.setRenderHint(QPainter::SmoothPixmapTransform);const QImage &source=layer.originalImage.isNull()?layer.image:layer.originalImage;const QRect sourceBounds=layerTransformStartRect_.toAlignedRect().intersected(source.rect());painter.drawImage(r,source,sourceBounds);painter.end();
        layer.image=std::move(scaled);refreshComposite();event->accept();return;
    }
    if(mode_==Mode::ObjectSelect && objectDragging_ && selectedExtraLayer_>=0 && (event->buttons()&Qt::LeftButton)){
        const QPointF uv=sphereUv(directionFromScreen(event->position()));
        int dx=int((uv.x()-objectLastUv_.x())*baseImage_.width());
        if(dx>baseImage_.width()/2)dx-=baseImage_.width();if(dx< -baseImage_.width()/2)dx+=baseImage_.width();
        int dy=int((uv.y()-objectLastUv_.y())*baseImage_.height());
        moveSelectedLayer(dx,dy);objectLastUv_=uv;event->accept();return;
    }
    if(mode_==Mode::ObjectSelect && objectSelecting_ && (event->buttons()&Qt::LeftButton)){
        const auto uv=sphereUv(directionFromScreen(event->position()));const int cx=int(uv.x()*objectSelection_.width()),cy=int(uv.y()*objectSelection_.height());
        const int radius=std::max(2,int(brushRadius_*objectSelection_.height()/180.0));
        for(int y=std::max(0,cy-radius);y<std::min(objectSelection_.height(),cy+radius+1);++y){auto *row=objectSelection_.scanLine(y);for(int x=0;x<objectSelection_.width();++x){int dx=std::abs(x-cx);dx=std::min(dx,objectSelection_.width()-dx);if(dx*dx+(y-cy)*(y-cy)<=radius*radius)row[x]=255;}}
        update();event->accept();return;
    }
    if(mode_==Mode::SphericalWarp && sphericalWarpDragging_ && (event->buttons() & Qt::LeftButton)){
        sphericalWarpEnd_=directionFromScreen(event->position());
        cursorDirection_=sphericalWarpEnd_;
        lastMouse_=event->pos();
        update();event->accept();return;
    }
    if (mode_==Mode::MeshWarp && meshCenter_ && meshDragging_ && meshDrag_>=0 && (event->buttons() & Qt::LeftButton)) {
        auto d=directionFromScreen(event->position()); float z=QVector3D::dotProduct(d,*meshCenter_);
        if(z>0) {
            QVector2D p(QVector3D::dotProduct(d,meshU_)/z/meshExtent_,QVector3D::dotProduct(d,meshV_)/z/meshExtent_);
            QVector2D node(-1.f+2.f*(meshDrag_%4)/3.f,-1.f+2.f*(meshDrag_/4)/3.f);
            auto off=(node-p)/float(std::max(0.01,toolStrength_));
            meshOffsets_[meshDrag_]=QVector2D(clampf(off.x(),-0.65f,0.65f),clampf(off.y(),-0.65f,0.65f));
        }
    } else if (painting_ && (event->buttons() & Qt::LeftButton)) {
        const auto next = directionFromScreen(event->position());
        if (lastStroke_) strokeBetween(*lastStroke_, next);
        else paintAt(next);
        lastStroke_ = next;
    } else if (dragging_ && (event->buttons() & (Qt::LeftButton | Qt::RightButton))) {
        const QPoint delta = event->pos() - lastMouse_;
        yaw_ += delta.x() * 0.22f;
        if (!poleView_) pitch_ = clampf(pitch_ + delta.y() * 0.22f, -89.9f, 89.9f);
        update();
    }
    // Compute after navigation, so the ring remains centered beneath the pointer.
    cursorDirection_ = directionFromScreen(event->position());
    lastMouse_ = event->pos();
    update(); // Redraw the cursor even when no mouse button is pressed.
    event->accept();
}
void SphereView::mouseReleaseEvent(QMouseEvent *event) {
    if(event->button()==Qt::LeftButton&&layerTransformDragging_){layerTransformDragging_=false;layerTransformHandle_=-1;revision_=nextRevision_++;setModified(revision_!=savedRevision_);update();event->accept();return;}
    if(event->button()==Qt::LeftButton&&(objectSelecting_||objectDragging_)){objectSelecting_=objectDragging_=false;event->accept();update();return;}
    if(event->button()==Qt::LeftButton)levelDragging_=false;
    if(event->button()==Qt::LeftButton && sphericalWarpDragging_){
        sphericalWarpEnd_=directionFromScreen(event->position());
        sphericalWarpDragging_=false;
        if((sphericalWarpStart_-sphericalWarpEnd_).lengthSquared()>1e-8f){
            pushUndo();
            const QRegion changed=SphericalLiquify::applyDrag(editLayer_,composite_,composite_,
                sphericalWarpStart_,sphericalWarpEnd_,brushRadius_,toolStrength_);
            if(!changed.isEmpty()){
                partialTextureDirty_+=changed;
                revision_=nextRevision_++;
                setModified(revision_!=savedRevision_);
                emit statusMessage(tr("Участок сферы перемещён. Ctrl+Z — отменить."));
            }else if(!undoStack_.isEmpty())undoStack_.removeLast();
        }
        update();event->accept();return;
    }
    if (event->button() == Qt::LeftButton) {
        meshDrag_ = -1;
        meshDragging_ = false;
        painting_ = false;
        lastStroke_.reset();
        cloneSnapshot_ = {};
    }
    dragging_ = false;
    update();
    event->accept();
}
void SphereView::wheelEvent(QWheelEvent *event) {
    fov_ = clampf(fov_ - event->angleDelta().y() / 120.0f * 4.0f, 20.0f, 110.0f);
    cursorDirection_ = directionFromScreen(event->position());
    update();
    event->accept();
}
void SphereView::enterEvent(QEnterEvent *event) {
    cursorInside_ = true;
    cursorDirection_ = directionFromScreen(event->position());
    update();
    QOpenGLWidget::enterEvent(event);
}
void SphereView::leaveEvent(QEvent *event) {
    cursorInside_ = false;
    update();
    QOpenGLWidget::leaveEvent(event);
}

void SphereView::roundObject() {
    if (mode_ != Mode::RoundObject || !roundCenter_ || roundContour_.size() < 4 || !hasImage()) {
        emit statusMessage(tr("Укажите центр и минимум четыре точки по контуру объекта.")); return;
    }
    const QVector3D c = *roundCenter_;
    const QVector3D axis = std::abs(c.y()) < 0.9f ? QVector3D(0,1,0) : QVector3D(1,0,0);
    const QVector3D u = QVector3D::crossProduct(axis,c).normalized();
    const QVector3D v = QVector3D::crossProduct(c,u).normalized();
    std::vector<std::pair<double,double>> samples;
    double target = 0, outer = 0;
    for (const auto &d : roundContour_) {
        double a = std::atan2(QVector3D::dotProduct(d,v), QVector3D::dotProduct(d,u));
        double r = std::acos(clampf(QVector3D::dotProduct(c,d),-1,1));
        if (r < 0.001 || r > PI/3) continue;
        samples.emplace_back(a,r); target += r; outer = std::max(outer,r);
    }
    if (samples.size() < 4) return;
    std::sort(samples.begin(),samples.end());
    target /= samples.size();
    for (size_t i=0;i<samples.size();++i) {
        double gap = (i+1<samples.size()?samples[i+1].first:samples.front().first+2*PI)-samples[i].first;
        if (gap > PI/2+0.01) { emit statusMessage(tr("Добавьте точки по всему контуру без больших промежутков.")); return; }
    }
    outer = std::min(double(PI)*0.49, outer*1.35);
    samples.insert(samples.begin(), {samples.back().first-2*PI,samples.back().second});
    samples.push_back({samples[1].first+2*PI,samples[1].second});
    const QImage source = composite_;
    pushUndo();
    const int w=source.width(), h=source.height();
    QRegion dirty;
    for (int y=0;y<h;++y) {
        double lat=PI*(0.5-(y+0.5)/h);
        if (std::abs(lat-std::asin(clampf(c.y(),-1,1)))>outer) continue;
        int start=-1;
        for (int x=0;x<w;++x) {
            const auto d=SphericalRaster::pixelDirection(x,y,w,h);
            double r=std::acos(clampf(QVector3D::dotProduct(c,d),-1,1));
            if (r>=outer || r<1e-7) {
                if(start>=0){dirty+=QRect(start,y,x-start,1);start=-1;} continue;
            }
            double a=std::atan2(QVector3D::dotProduct(d,v),QVector3D::dotProduct(d,u));
            auto hi=std::upper_bound(samples.begin(),samples.end(),a,[](double x,const auto &p){return x<p.first;});
            if(hi==samples.begin()||hi==samples.end()) continue;
            auto lo=hi-1;
            double t=(a-lo->first)/std::max(1e-9,hi->first-lo->first);
            double old=lo->second+(hi->second-lo->second)*t;
            double desired=old+(target-old)*toolStrength_;
            double sr=r<=desired?r*old/desired:old+(r-desired)*(outer-old)/(outer-desired);
            const auto tangent=(d-c*float(std::cos(r))).normalized();
            auto p=SphericalRaster::sampleDirection(source,c*float(std::cos(sr))+tangent*float(std::sin(sr)));
            QColor color=QColor::fromRgb(p);
            editLayer_.setPixelColor(x,y,color); composite_.setPixelColor(x,y,color);
            if(start<0)start=x;
        }
        if(start>=0)dirty+=QRect(start,y,w-start,1);
    }
    partialTextureDirty_+=dirty; revision_=nextRevision_++; setModified(revision_!=savedRevision_);
    roundCenter_.reset();roundContour_.clear();update();
    emit statusMessage(tr("Округление применено. Ctrl+Z — отменить."));
}

void SphereView::resetMesh() {
    meshCenter_.reset(); meshOffsets_.clear(); meshDrag_=-1; update();
}
void SphereView::applyMesh() {
    if (!meshCenter_ || meshOffsets_.size()!=16 || mode_!=Mode::MeshWarp) return;
    bool changed=false; for(const auto &o:meshOffsets_) if(!o.isNull()) changed=true;
    if(!changed){resetMesh();return;}
    const QImage source=composite_;
    pushUndo();
    QRegion dirty;
    for(int y=0;y<source.height();++y) {
        int start=-1;
        for(int x=0;x<source.width();++x) {
            auto d=SphericalRaster::pixelDirection(x,y,source.width(),source.height());
            float z=QVector3D::dotProduct(d,*meshCenter_);
            float px=QVector3D::dotProduct(d,meshU_)/std::max(z,1e-8f)/meshExtent_;
            float py=QVector3D::dotProduct(d,meshV_)/std::max(z,1e-8f)/meshExtent_;
            if(z<=0 || std::abs(px)>=1 || std::abs(py)>=1) {
                if(start>=0){dirty+=QRect(start,y,x-start,1);start=-1;} continue;
            }
            float gx=(px+1)*1.5f,gy=(py+1)*1.5f;
            int ix=std::min(2,int(gx)),iy=std::min(2,int(gy)),k=iy*4+ix;
            float fx=gx-ix,fy=gy-iy;
            auto off=((meshOffsets_[k]*(1-fx)+meshOffsets_[k+1]*fx)*(1-fy)+(meshOffsets_[k+4]*(1-fx)+meshOffsets_[k+5]*fx)*fy)*float(toolStrength_);
            auto sample=(*meshCenter_+meshExtent_*((px+off.x())*meshU_+(py+off.y())*meshV_)).normalized();
            auto color=QColor::fromRgb(SphericalRaster::sampleDirection(source,sample));
            editLayer_.setPixelColor(x,y,color); composite_.setPixelColor(x,y,color);
            if(start<0)start=x;
        }
        if(start>=0)dirty+=QRect(start,y,source.width()-start,1);
    }
    partialTextureDirty_+=dirty; revision_=nextRevision_++;setModified(revision_!=savedRevision_);resetMesh();
    emit statusMessage(tr("Деформация сетки применена. Ctrl+Z — отменить."));
}

void SphereView::resetLine() { linePoints_.clear(); update(); }
void SphereView::straightenLine() {
    if(mode_!=Mode::Straighten || linePoints_.size()<3 || !hasImage()) {
        emit statusMessage(tr("Укажите минимум три точки линии.")); return;
    }
    const auto a=linePoints_.front(), b=linePoints_.back();
    const auto cross=QVector3D::crossProduct(a,b);
    const float length=std::acos(clampf(QVector3D::dotProduct(a,b),-1,1));
    if(cross.length()<0.001f || length>2.6f) { emit statusMessage(tr("Выберите более короткий участок линии.")); return; }
    const auto n=cross.normalized(), t=QVector3D::crossProduct(n,a).normalized();
    std::vector<std::pair<float,float>> samples;
    float maxOffset=0;
    for(const auto &d:linePoints_) {
        float x=std::atan2(QVector3D::dotProduct(d,t),QVector3D::dotProduct(d,a));
        float y=std::asin(clampf(QVector3D::dotProduct(d,n),-1,1));
        if(!samples.empty() && x<=samples.back().first+0.00001f) {
            emit statusMessage(tr("Точки должны идти последовательно от начала к концу.")); return;
        }
        samples.emplace_back(x,y); maxOffset=std::max(maxOffset,std::abs(y));
    }
    samples.front()={0,0}; samples.back()={length,0};
    if(maxOffset<0.00001f || toolStrength_<=0) { resetLine(); return; }
    const float radius=std::max(float(brushRadius_)*rad,2.f*maxOffset+0.001f);
    if(radius>1.2f) {emit statusMessage(tr("Слишком сильное искривление. Разделите линию на участки."));return;}
    const QImage source=composite_; pushUndo();
    QRegion dirty;
    for(int y=0;y<source.height();++y) {
        int start=-1;
        for(int x=0;x<source.width();++x) {
            auto d=SphericalRaster::pixelDirection(x,y,source.width(),source.height());
            float along=std::atan2(QVector3D::dotProduct(d,t),QVector3D::dotProduct(d,a));
            float across=std::asin(clampf(QVector3D::dotProduct(d,n),-1,1));
            if(along<=0 || along>=length || std::abs(across)>=radius) {
                if(start>=0){dirty+=QRect(start,y,x-start,1);start=-1;} continue;
            }
            auto hi=std::upper_bound(samples.begin(),samples.end(),along,[](float v,const auto &p){return v<p.first;});
            if(hi==samples.end()||hi==samples.begin()) continue;
            auto lo=hi-1;
            float f=(along-lo->first)/(hi->first-lo->first);
            float offset=lo->second+(hi->second-lo->second)*f;
            float desired=offset*(1-float(toolStrength_));
            float original=across;
            if(across<=desired) original=-radius+(across+radius)*(offset+radius)/(desired+radius);
            else original=offset+(across-desired)*(radius-offset)/(radius-desired);
            auto direction=(a*std::cos(along)+t*std::sin(along))*std::cos(original)+n*std::sin(original);
            auto color=QColor::fromRgb(SphericalRaster::sampleDirection(source,direction));
            editLayer_.setPixelColor(x,y,color); composite_.setPixelColor(x,y,color);
            if(start<0)start=x;
        }
        if(start>=0)dirty+=QRect(start,y,source.width()-start,1);
    }
    partialTextureDirty_+=dirty; revision_=nextRevision_++; setModified(revision_!=savedRevision_);
    resetLine(); emit statusMessage(tr("Линия выпрямлена. Ctrl+Z — отменить."));
}

void SphereView::showPole(int pole) {
    if (!poleView_) { savedPitch_=pitch_; savedFov_=fov_; }
    poleView_=pole; pitch_=90.f*float(pole); fov_=90.f;
    cursorInside_=false; update();
    emit statusMessage(pole>0?tr("Зенит: сферические инструменты доступны, перетаскивание вращает вид."):tr("Надир: сферические инструменты доступны, перетаскивание вращает вид."));
}
void SphereView::showZenith(){showPole(1);}
void SphereView::showNadir(){showPole(-1);}
void SphereView::showHorizon(){
    pitch_=poleView_?savedPitch_:0.f;
    if(poleView_) fov_=savedFov_;
    poleView_=0; cursorInside_=false; update();
}
void SphereView::repairPole(){
    if(!poleView_ || !hasImage()){emit statusMessage(tr("Сначала выберите зенит или надир."));return;}
    if(toolStrength_<=0) return;
    const QImage source=composite_;
    const float radius=float(brushRadius_)*rad;
    const float strength=float(toolStrength_);
    const int w=source.width(),h=source.height();
    const int rows=std::min(h,int(std::ceil(radius*h/PI)));
    if(rows<1)return;
    pushUndo();
    // Blend azimuthal neighbours near the singularity; keep the outer cap unchanged.
    for(int j=0;j<rows;++j){
        int y=poleView_>0?j:h-1-j;
        float theta=float(PI)*(j+0.5f)/h;
        float f=clampf(1-theta/radius,0,1);
        float weight=strength*f*f*(3-2*f);
        if(weight<=0)continue;
        for(int x=0;x<w;++x){
            float rr=0,gg=0,bb=0;
            constexpr int taps=16;
            for(int k=0;k<taps;++k){
                float shift=(float(k)/(taps-1)-0.5f)*f*w;
                int sx=(x+int(std::round(shift))+w)%w;
                auto c=source.pixelColor(sx,y);rr+=c.redF();gg+=c.greenF();bb+=c.blueF();
            }
            auto c=source.pixelColor(x,y);
            auto out=QColor::fromRgbF(c.redF()*(1-weight)+rr/taps*weight,c.greenF()*(1-weight)+gg/taps*weight,c.blueF()*(1-weight)+bb/taps*weight,1);
            editLayer_.setPixelColor(x,y,out);composite_.setPixelColor(x,y,out);
        }
    }
    partialTextureDirty_+=QRect(0,poleView_>0?0:h-rows,w,rows);
    revision_=nextRevision_++;setModified(revision_!=savedRevision_);update();
    emit statusMessage(tr("Полюс сглажен. Ctrl+Z — отменить."));
}

void SphereView::smartSelect(const QVector3D &center,int operation){
    const auto u=QVector3D::crossProduct(std::abs(center.y())<0.9f?QVector3D(0,1,0):QVector3D(1,0,0),center).normalized();
    const auto v=QVector3D::crossProduct(center,u).normalized();
    const float extent=std::tan(std::clamp(fov_*0.5f,15.f,55.f)*rad);
    const QImage source=composite_;
    const auto request=++selectionRequest_,doc=documentId_,rev=revision_;
    const QString path=QCoreApplication::applicationDirPath()+"/models/sam_point.onnx";
    auto *watcher=new QFutureWatcher<AiEngine::Result>(this);
    connect(watcher,&QFutureWatcher<AiEngine::Result>::finished,this,[=,this]{
        auto result=watcher->result();watcher->deleteLater();
        if(request!=selectionRequest_||doc!=documentId_||rev!=revision_)return;
        if(!result.error.isEmpty()||result.image.isNull()){emit statusMessage(result.error);return;}
        if(operation==0||aiMask_.isNull()){aiMask_=QImage(source.size(),QImage::Format_Grayscale8);aiMask_.fill(0);}
        const auto mask=result.image;
        for(int y=0;y<source.height();++y)for(int x=0;x<source.width();++x){
            auto d=SphericalRaster::pixelDirection(x,y,source.width(),source.height());
            float z=QVector3D::dotProduct(d,center);if(z<=0)continue;
            float px=QVector3D::dotProduct(d,u)/z/extent,py=QVector3D::dotProduct(d,v)/z/extent;
            if(std::abs(px)>=1||std::abs(py)>=1)continue;
            int mx=std::clamp(int((px+1)*0.5f*mask.width()),0,mask.width()-1);
            int my=std::clamp(int((1-py)*0.5f*mask.height()),0,mask.height()-1);
            if(mask.constScanLine(my)[mx]>127)aiMask_.scanLine(y)[x]=operation<0?0:255;
        }
        hasAiSelection_=true;fullMaskDirty_=true;update();emit statusMessage(tr("Умное выделение завершено."));
    });
    emit statusMessage(tr("SAM: выделение объекта…"));
    watcher->setFuture(QtConcurrent::run([=]{
        QImage patch(1024,1024,QImage::Format_RGB32);
        for(int y=0;y<1024;++y)for(int x=0;x<1024;++x){
            auto d=(center+extent*((2.f*(x+0.5f)/1024-1)*u+(1-2.f*(y+0.5f)/1024)*v)).normalized();
            patch.setPixel(x,y,SphericalRaster::sampleDirection(source,d));
        }
        return AiEngine::segment(path,patch);
    }));
}

void SphereView::showSeam(){
    showHorizon();pitch_=0; yaw_=180;cursorInside_=false;update();
}
void SphereView::smartSeam(){
    if(!hasImage()||toolStrength_<=0)return;
    pushUndo();
    auto dirty=SphericalAI::smartSeam(editLayer_,composite_,std::max(2,int(brushRadius_*baseImage_.width()/360)),toolStrength_);
    if(dirty.isEmpty())return;
    partialTextureDirty_+=dirty;revision_=nextRevision_++;setModified(revision_!=savedRevision_);
    showSeam();emit statusMessage(tr("Умный шов: совмещение и цветокоррекция. Ctrl+Z — отменить."));
}
void SphereView::selectSeamForAi(){
    if(!hasImage())return;
    setMode(Mode::AiInpaint);
    clearAiSelection();
    aiMask_=QImage(baseImage_.size(),QImage::Format_Grayscale8);aiMask_.fill(0);
    const int half=std::clamp(int(brushRadius_*baseImage_.width()/360),1,std::max(1,std::min(256,baseImage_.width()/4)));
    const int height=std::min(768,baseImage_.height());
    const int top=(baseImage_.height()-height)/2;
    for(int y=top;y<top+height;++y)for(int d=0;d<half;++d){
        aiMask_.scanLine(y)[d]=255;aiMask_.scanLine(y)[baseImage_.width()-1-d]=255;
    }
    hasAiSelection_=true;fullMaskDirty_=true;showSeam();
    emit statusMessage(tr("Центральный участок шва выделен. Нажмите «Применить ИИ»."));
}

void SphereView::previewSeam(){
    if(!hasImage()||toolStrength_<=0)return;
    QImage layer=editLayer_, image=composite_;
    auto dirty=SphericalAI::smartSeam(layer,image,std::max(2,int(brushRadius_*baseImage_.width()/360)),toolStrength_);
    if(dirty.isEmpty())return;
    showSeam();
    // Modal comparison keeps editing and saving disabled until a decision.
    QImage original=composite_;
    QMessageBox dialog(QMessageBox::Question,tr("Предпросмотр шва"),tr("Сравните результат на сфере."),QMessageBox::NoButton,this);
    auto *toggle=dialog.addButton(tr("До / После"),QMessageBox::ActionRole);
    auto *apply=dialog.addButton(tr("Применить"),QMessageBox::AcceptRole);
    dialog.addButton(tr("Отмена"),QMessageBox::RejectRole);
    bool after=true;
    composite_=image;fullTextureDirty_=true;update();
    connect(toggle,&QAbstractButton::clicked,&dialog,[&]{after=!after;composite_=after?image:original;fullTextureDirty_=true;update();});
    dialog.exec();
    composite_=original;fullTextureDirty_=true;
    if(dialog.clickedButton()==apply){
        pushUndo();editLayer_=layer;composite_=image;revision_=nextRevision_++;setModified(revision_!=savedRevision_);
    }
    update();
}

void SphereView::diagnosePanorama(){
    if(!hasImage())return;
    clearDiagnostics();
    const QImage img=composite_.scaled(1024,512,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    struct Issue{QString name;int x,y;double score;};
    QVector<Issue> issues;
    auto gray=[&](int x,int y){return qGray(img.pixel((x+1024)%1024,std::clamp(y,0,511)));};
    for(int y=16;y<512;y+=32){
        double seam=0,normal=0;int n=0;
        for(int j=std::max(0,y-16);j<std::min(512,y+16);++j){
            seam+=std::abs(gray(0,j)-gray(1023,j));
            normal+=(std::abs(gray(0,j)-gray(1,j))+std::abs(gray(1023,j)-gray(1022,j)))*0.5;
            ++n;
        }
        if(seam/n>18 && seam>2.5*(normal+n))issues.push_back({tr("Перепад на шве"),0,y,seam/n});
    }
    for(int y=32;y<480;y+=64)for(int x=32;x<1024;x+=64){
        double edge=0,lap=0;int n=0;
        for(int j=y-24;j<y+24;j+=2)for(int i=x-24;i<x+24;i+=2){
            int c=gray(i,j);
            edge+=std::abs(gray(i+1,j)-gray(i-1,j))+std::abs(gray(i,j+1)-gray(i,j-1));
            lap+=std::abs(4*c-gray(i+1,j)-gray(i-1,j)-gray(i,j+1)-gray(i,j-1));++n;
        }
        if(edge/n>4 && lap/(edge+1)<0.18)issues.push_back({tr("Возможное размытие"),x,y,edge/(lap+1)});
    }
    // Estimate a dominant sinusoidal edge near the equator. A tilted
    // great circle projects approximately as a sinusoid for small tilts.
    double aa=0,bb=0,energy=0;int valid=0;
    for(int x=8;x<1024;x+=16){
        int bestY=256,best=0;
        for(int y=192;y<=320;++y){
            int g=std::abs(gray(x,y+2)-gray(x,y-2));
            if(g>best){best=g;bestY=y;}
        }
        if(best<35)continue;
        double angle=x*360.0/1024*rad;
        aa+=(bestY-256)*std::sin(angle);bb+=(bestY-256)*std::cos(angle);
        energy+=(bestY-256)*(bestY-256);++valid;
    }
    if(valid>=40){
        aa*=2.0/valid;bb*=2.0/valid;
        double amplitude=std::hypot(aa,bb);
        if(amplitude>9 && amplitude*amplitude*valid/2>energy*0.65){
            for(int x=128;x<1024;x+=256){
                double angle=x*360.0/1024*rad;
                issues.push_back({tr("Возможный наклон горизонта"),x,int(256+aa*std::sin(angle)+bb*std::cos(angle)),amplitude*180/512});
            }
        }
    }
    // Compare directional gradients after compensating for spherical
    // longitude compression. This is a heuristic, not object recognition.
    for(int y: {16,32,479,495}){
        double latitude=(90-y*180.0/512)*rad;
        int dx=std::clamp(int(std::lround(1/std::max(0.08,std::cos(latitude)))),1,12);
        for(int x=64;x<1024;x+=128){
            double gx=0,gy=0;int n=0;
            for(int j=y-6;j<=y+6;j+=2)for(int i=x-48;i<=x+48;i+=4){
                gx+=std::abs(gray(i+dx,j)-gray(i-dx,j));
                gy+=std::abs(gray(i,j+1)-gray(i,j-1));++n;
            }
            if(gy/n>8 && gx<gy*0.22)issues.push_back({tr("Возможное растяжение полюса"),x,y,gy/(gx+1)});
        }
    }
    diagnosticDocument_=documentId_;diagnosticRevision_=revision_;
    for(const auto &i:issues){
        QColor color= i.name==tr("Перепад на шве")?QColor(255,80,70):
            i.name==tr("Возможное размытие")?QColor(255,190,40):
            i.name==tr("Возможный наклон горизонта")?QColor(70,210,255):QColor(220,100,255);
        diagnosticMarks_.push_back({SphericalRaster::pixelDirection(i.x,i.y,1024,512),color,i.name});
    }
    update();
    if(issues.isEmpty()){emit statusMessage(tr("Диагностика: явных перепадов шва и подозрительного размытия не найдено."));return;}
    QStringList choices;
    for(const auto &i:issues)choices<<tr("%1 — долгота %2°, широта %3°").arg(i.name).arg(i.x*360.0/1024-180,0,'f',1).arg(90-i.y*180.0/512,0,'f',1);
    bool ok=false;
    QString choice=QInputDialog::getItem(this,tr("Диагностика панорамы"),tr("Подозрительные области (эвристическая оценка). Выберите область для просмотра:"),choices,0,false,&ok);
    if(!ok)return;
    int index=choices.indexOf(choice);if(index<0)return;
    const auto i=issues[index];
    showHorizon();yaw_=180.f-i.x*360.f/1024;pitch_=i.y*180.f/512-90.f;fov_=55;update();
    emit statusMessage(i.name);
}

void SphereView::clearDiagnostics(){ diagnosticMarks_.clear(); update(); }

bool SphereView::prepareObjectRemoval(){
    if(!hasAiSelection_||aiMask_.isNull())return false;
    // Expand the mask slightly to include antialiased object boundaries.
    const QImage original=aiMask_;
    const int w=original.width(),h=original.height();
    const int radius=std::clamp(w/1024,2,12);
    QImage expanded=original;
    for(int y=0;y<h;++y){
        auto *dst=expanded.scanLine(y);
        const auto *src=original.constScanLine(y);
        for(int x=0;x<w;++x)if(src[x]>127){
            for(int d=-radius;d<=radius;++d)dst[(x+d+w)%w]=255;
        }
    }
    const QImage horizontal=expanded;
    for(int y=0;y<h;++y){
        auto *dst=expanded.scanLine(y);
        for(int j=std::max(0,y-radius);j<=std::min(h-1,y+radius);++j){
            const auto *src=horizontal.constScanLine(j);
            for(int x=0;x<w;++x)dst[x]=std::max(dst[x],src[x]);
        }
    }
    ++selectionRequest_;
    aiMask_=expanded;fullMaskDirty_=true;
    setMode(Mode::AiInpaint);
    update();return true;
}

void SphereView::autoLevelHorizon(){
    if(!hasImage())return;
    const QImage small=composite_.scaled(1024,512,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    // Fit a great-circle plane to strong near-equatorial horizontal edges.
    struct Point { double a,b,z; };
    std::vector<Point> points;
    for(int x=8;x<1024;x+=16){
        int best=0,by=256;
        for(int y=170;y<=342;++y){
            int g=0;
            for(int dx=-3;dx<=3;++dx)
                g+=std::abs(qGray(small.pixel(x+dx,y+2))-qGray(small.pixel(x+dx,y-2)));
            if(g>best){best=g;by=y;}
        }
        if(best<245)continue;
        double lon=(x+0.5)*2*PI/1024-PI;
        double lat=PI/2-(by+0.5)*PI/512;
        points.push_back({std::sin(lon),std::cos(lon),std::tan(lat)});
    }
    double a=0,b=0;
    int count=0;
    for(int pass=0;pass<4;++pass){
        double aa=0,ab=0,bb=0,az=0,bz=0;count=0;
        for(const auto &p:points){
            if(pass && std::abs(p.z-a*p.a-b*p.b)>0.065)continue;
            aa+=p.a*p.a;ab+=p.a*p.b;bb+=p.b*p.b;az+=p.a*p.z;bz+=p.b*p.z;++count;
        }
        double det=aa*bb-ab*ab;
        if(count<24||det<1e-6)break;
        a=(az*bb-bz*ab)/det;b=(bz*aa-az*ab)/det;
    }
    if(count<24||count<double(points.size())*0.65){
        QMessageBox::information(this,tr("Горизонт"),tr("Не удалось надёжно определить горизонт. Панорама не изменена."));return;
    }
    QVector3D normal(float(-a),1.f,float(b));normal.normalize();
    double tilt=std::acos(std::clamp(double(normal.y()),-1.0,1.0))/rad;
    if(tilt<0.25){emit statusMessage(tr("Заметного наклона горизонта не найдено."));return;}
    if(tilt>25){emit statusMessage(tr("Слишком большой или недостоверный наклон. Коррекция отменена."));return;}
    bool ok=false;
    double percent=QInputDialog::getDouble(this,tr("Выравнивание горизонта"),
        tr("Оценка наклона: %1°. Сила коррекции (%):").arg(tilt,0,'f',1),100,0,100,0,&ok);
    if(!ok||percent<=0)return;
    const QQuaternion rotation=QQuaternion::slerp(QQuaternion(),QQuaternion::rotationTo(QVector3D(0,1,0),normal),float(percent/100));
    const QImage original=composite_;
    QImage result(original.size(),QImage::Format_RGBA8888);
    if(result.isNull())return;
    for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
        auto d=SphericalRaster::pixelDirection(x,y,result.width(),result.height());
        result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,rotation.rotatedVector(d))));
    }
    QMessageBox dialog(QMessageBox::Question,tr("Горизонт"),tr("Проверьте результат на сфере."),QMessageBox::NoButton,this);
    auto *toggle=dialog.addButton(tr("До / После"),QMessageBox::ActionRole);
    auto *apply=dialog.addButton(tr("Применить"),QMessageBox::AcceptRole);
    dialog.addButton(tr("Отмена"),QMessageBox::RejectRole);
    bool after=true;
    composite_=result;fullTextureDirty_=true;update();
    connect(toggle,&QPushButton::clicked,&dialog,[&]{after=!after;composite_=after?result:original;fullTextureDirty_=true;update();});
    dialog.exec();
    composite_=original;fullTextureDirty_=true;
    if(dialog.clickedButton()==apply){
        pushUndo();editLayer_=result;composite_=result;
        clearAiSelection();clearDiagnostics();resetMesh();roundCenter_.reset();roundContour_.clear();linePoints_.clear();
        revision_=nextRevision_++;setModified(revision_!=savedRevision_);
    }
    update();
}

void SphereView::localColorCorrection(){
    if(!hasImage()||!hasAiSelection_||aiMask_.isNull()){
        QMessageBox::information(this,tr("Цветокоррекция"),tr("Сначала выделите объект умным выделением или кистью ИИ."));return;
    }
    const QImage original=composite_, mask=aiMask_;
    const bool showMask=hasAiSelection_;
    ++selectionRequest_;
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Локальная цветокоррекция"));
    auto *layout=new QFormLayout(&dialog);
    QSlider *sliders[6];
    const QString names[]={tr("Яркость"),tr("Контраст"),tr("Насыщенность"),tr("Температура"),tr("Тени"),tr("Света")};
    for(int i=0;i<6;++i){
        sliders[i]=new QSlider(Qt::Horizontal,&dialog);
        sliders[i]->setRange(-100,100);sliders[i]->setValue(0);
        layout->addRow(names[i],sliders[i]);
    }
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);
    layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);
    layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QImage corrected=original;
    auto render=[&]{
        corrected=original;
        float v[6];for(int i=0;i<6;++i)v[i]=sliders[i]->value()/100.f;
        for(int y=0;y<original.height();++y){
            const auto *m=mask.constScanLine(y);
            for(int x=0;x<original.width();++x){
                if(!m[x])continue;
                auto c=original.pixelColor(x,y);
                float rgb[]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                float lum=0.2126f*rgb[0]+0.7152f*rgb[1]+0.0722f*rgb[2];
                float tone=v[0]*0.25f+v[4]*0.35f*(1-lum)*(1-lum)+v[5]*0.35f*lum*lum;
                float weight=m[x]/255.f;
                for(int k=0;k<3;++k){
                    float z=(rgb[k]-lum)*(1+v[2])+lum;
                    z=(z-0.5f)*(1+v[1])+0.5f+tone;
                    z+=v[3]*0.12f*(k==0?1.f:k==2?-1.f:0.f);
                    rgb[k]+=weight*(std::clamp(z,0.f,1.f)-rgb[k]);
                }
                corrected.setPixelColor(x,y,QColor::fromRgbF(rgb[0],rgb[1],rgb[2],c.alphaF()));
            }
        }
        composite_=before->isChecked()?original:corrected;fullTextureDirty_=true;update();
    };
    const bool gpuPreview=isValid() && shader_ && shader_->isLinked();
    auto preview=[&]{
        if(!gpuPreview){render();return;}
        for(int i=0;i<6;++i)colorValues_[i]=sliders[i]->value()/100.f;
        colorPreview_=!before->isChecked();update();
    };
    for(auto *slider:sliders)connect(slider,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    hasAiSelection_=false;update();
    int decision=dialog.exec();
    colorPreview_=false;
    if(decision==QDialog::Accepted){
        bool gpuApplied=false;
        QString gpuError;
        if(gpuPreview && context() && isValid()){
            GpuImageProcessor::GpuImageProcessor::Grade grade;
            grade.brightness=sliders[0]->value()/100.f;
            grade.contrast=sliders[1]->value()/100.f;
            grade.saturation=sliders[2]->value()/100.f;
            grade.temperature=sliders[3]->value()/100.f;
            grade.shadows=sliders[4]->value()/100.f;
            grade.highlights=sliders[5]->value()/100.f;
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(original,mask,true,grade,&corrected,&gpuError,2048);
            doneCurrent();
        }
        if(!gpuApplied){
            render();
            if(gpuPreview)emit statusMessage(tr("Локальная коррекция: CPU-режим (%1)").arg(gpuError));
        }else emit statusMessage(tr("Локальная цветокоррекция обработана на GPU тайлами."));
    }
    composite_=original;hasAiSelection_=showMask;fullTextureDirty_=true;
    if(decision==QDialog::Accepted && corrected!=original){
        pushUndo();
        for(int y=0;y<original.height();++y){
            const auto *m=mask.constScanLine(y);
            for(int x=0;x<original.width();++x)if(m[x]){
                auto c=corrected.pixelColor(x,y);
                if(c!=original.pixelColor(x,y))editLayer_.setPixelColor(x,y,c);
            }
        }
        composite_=corrected;revision_=nextRevision_++;setModified(revision_!=savedRevision_);
        clearAiSelection();
    }
    update();
}

void SphereView::roundFromSelection(){
    if(!hasImage()||!hasAiSelection_||aiMask_.isNull()){
        emit statusMessage(tr("Сначала выделите объект кистью или MobileSAM."));return;
    }
    bool ok=false;
    const QStringList options={QStringLiteral("8"),QStringLiteral("16"),QStringLiteral("32"),QStringLiteral("64"),QStringLiteral("128")};
    int n=QInputDialog::getItem(this,tr("Округление по выделению"),tr("Количество точек контура:"),options,2,false,&ok).toInt();
    if(!ok||n<8)return;
    const QImage mask=aiMask_.scaled(2048,1024,Qt::IgnoreAspectRatio,Qt::SmoothTransformation).convertToFormat(QImage::Format_Grayscale8);
    const int w=mask.width(),h=mask.height();
    QVector3D sum;double weight=0;
    for(int y=0;y<h;++y){
        float area=std::sin(PI*(y+0.5f)/h);
        const auto *row=mask.constScanLine(y);
        for(int x=0;x<w;++x)if(row[x]>127){
            sum+=SphericalRaster::pixelDirection(x,y,w,h)*area;weight+=area;
        }
    }
    if(weight<1||sum.length()/weight<0.65){
        emit statusMessage(tr("Выделение пустое или слишком большое для округления."));return;
    }
    const QVector3D c=sum.normalized();
    const QVector3D u=QVector3D::crossProduct(std::abs(c.y())<0.9f?QVector3D(0,1,0):QVector3D(1,0,0),c).normalized();
    const QVector3D v=QVector3D::crossProduct(c,u).normalized();
    std::vector<double> radii(n,0.0);
    for(int y=0;y<h;++y){
        const auto *row=mask.constScanLine(y);
        for(int x=0;x<w;++x)if(row[x]>127){
            if(row[(x+w-1)%w]>127 && row[(x+1)%w]>127 &&
                mask.constScanLine(std::max(0,y-1))[x]>127 &&
                mask.constScanLine(std::min(h-1,y+1))[x]>127)continue;
            auto d=SphericalRaster::pixelDirection(x,y,w,h);
            double r=std::acos(clampf(QVector3D::dotProduct(c,d),-1,1));
            if(r>PI/3){emit statusMessage(tr("Объект слишком велик для радиального округления."));return;}
            double a=std::atan2(QVector3D::dotProduct(d,v),QVector3D::dotProduct(d,u));
            int k=(int(std::lround(a*n/(2*PI)))%n+n)%n;
            radii[k]=std::max(radii[k],r);
        }
    }
    int populated=0;for(double r:radii)if(r>0.001)++populated;
    if(populated<n/2){emit statusMessage(tr("Недостаточно точек контура. Выберите меньше точек или уточните маску."));return;}
    const auto raw=radii;
    for(int k=0;k<n;++k)if(radii[k]<=0.001){
        int l=1,r=1;while(raw[(k+n-l)%n]<=0.001)++l;while(raw[(k+r)%n]<=0.001)++r;
        radii[k]=(raw[(k+n-l)%n]*r+raw[(k+r)%n]*l)/(l+r);
    }
    const auto filled=radii;
    setMode(Mode::RoundObject);
    roundCenter_=c;
    for(int k=0;k<n;++k){
        double a=k*2*PI/n;
        double r=(filled[(k+n-1)%n]+2*filled[k]+filled[(k+1)%n])/4;
        roundContour_.append((c*float(std::cos(r))+(u*float(std::cos(a))+v*float(std::sin(a)))*float(std::sin(r))).normalized());
    }
    clearAiSelection();update();
    emit statusMessage(tr("Центр и %1 точек готовы. Настройте силу и нажмите «Применить округление».").arg(n));
}

void SphereView::manualLevelHorizon(){
    if(!hasImage()||levelPreview_)return;
    setMode(Mode::Navigate);showHorizon();
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    const bool maskVisible=hasAiSelection_;hasAiSelection_=false;
    ++selectionRequest_;
    auto *dialog=new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("Смещение текстуры по сфере"));
    auto *layout=new QFormLayout(dialog);
    auto *hint=new QLabel(tr("ЛКМ — смещение текстуры; Shift+ЛКМ — крен; ПКМ — осмотр."),dialog);
    hint->setWordWrap(true);layout->addRow(hint);
    QSlider *sliders[3];
    const QString labels[]={tr("Наклон X"),tr("Поворот Y"),tr("Крен Z")};
    for(int i=0;i<3;++i){
        sliders[i]=new QSlider(Qt::Horizontal,dialog);sliders[i]->setRange(-1800,1800);
        sliders[i]->setValue(0);layout->addRow(labels[i],sliders[i]);
    }
    auto *reset=new QPushButton(tr("Сбросить"),dialog);layout->addRow(reset);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,dialog);layout->addRow(buttons);
    levelRotation_=QQuaternion();levelPreview_=true;update();
    auto refresh=[this,x=sliders[0],y=sliders[1],z=sliders[2]]{
        levelRotation_=QQuaternion::fromEulerAngles(x->value()/10.f,y->value()/10.f,z->value()/10.f);update();
    };
    for(auto *slider:sliders)connect(slider,&QSlider::valueChanged,dialog,[refresh](int){refresh();});
    connect(this,&SphereView::levelRotationChanged,dialog,[this,x=sliders[0],y=sliders[1],z=sliders[2]]{
        const auto a=levelRotation_.toEulerAngles();
        const QSignalBlocker bx(x),by(y),bz(z);
        x->setValue(qRound(a.x()*10));y->setValue(qRound(a.y()*10));z->setValue(qRound(a.z()*10));
    });
    connect(reset,&QPushButton::clicked,dialog,[x=sliders[0],y=sliders[1],z=sliders[2]]{x->setValue(0);y->setValue(0);z->setValue(0);});
    connect(buttons,&QDialogButtonBox::accepted,dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
    connect(dialog,&QDialog::finished,this,[=,this](int decision){
        auto rotation=levelRotation_;levelPreview_=false;levelDragging_=false;
        if(doc!=documentId_||rev!=revision_){update();return;}
        hasAiSelection_=maskVisible;
        if(decision==QDialog::Accepted && !rotation.isIdentity()){
            QImage result(original.size(),QImage::Format_RGBA8888);
            if(!result.isNull()){
                for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
                    auto d=SphericalRaster::pixelDirection(x,y,result.width(),result.height());
                    result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,rotation.rotatedVector(d))));
                }
                pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;
                revision_=nextRevision_++;setModified(revision_!=savedRevision_);
                clearAiSelection();clearDiagnostics();
                emit statusMessage(tr("Ориентация сферы применена. Сохраните панораму."));
            }
        }
        update();
    });
    dialog->show();
}

void SphereView::stretchPoleTexture(bool cylindrical){
    if(!hasImage()||levelPreview_||poleStretchPreview_)return;
    setMode(Mode::Navigate);
    if(cylindrical)showZenith();else showHorizon();
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    auto *dialog=new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(cylindrical?tr("Раскрытие и сжатие полюса"):tr("Натяжение текстуры от полюса"));
    auto *layout=new QFormLayout(dialog);
    auto *slider=new QSlider(Qt::Horizontal,dialog);
    slider->setRange(cylindrical?-100:-900,cylindrical?100:900);slider->setValue(0);
    auto *pole=new QComboBox(dialog);pole->addItems({tr("Зенит (верх)"),tr("Надир (низ)")});
    if(cylindrical){slider->setRange(0,100);layout->addRow(tr("Полюс"),pole);}else pole->hide();
    auto *operation=new QComboBox(dialog);operation->addItems({tr("Раскрытие"),tr("Сжатие")});
    if(cylindrical)layout->addRow(tr("Режим"),operation);else operation->hide();
    layout->addRow(cylindrical?tr("Сила (%)"):tr("К надиру / к зениту"),slider);
    auto *extent=new QSpinBox(dialog);extent->setRange(10,90);extent->setValue(90);extent->setSuffix(QStringLiteral("°"));
    if(cylindrical)layout->addRow(tr("Высота области от полюса"),extent);else extent->hide();
    auto *label=new QLabel(tr("0°"),dialog);layout->addRow(label);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,dialog);layout->addRow(buttons);
    poleStretch_=0;poleOpening_=true;poleCylinder_=cylindrical;poleCylinderExtent_=0.5f;poleStretchPreview_=true;update();
    connect(operation,&QComboBox::currentIndexChanged,dialog,[this](int index){poleOpening_=index==0;update();});
    connect(extent,&QSpinBox::valueChanged,dialog,[this](int value){poleCylinderExtent_=value/180.f;update();});
    connect(slider,&QSlider::valueChanged,dialog,[=,this](int value){
        poleStretch_=cylindrical?(pole->currentIndex()==0?1.f:-1.f)*value/100.f:value/1800.f;label->setText(cylindrical?QString::number(value)+QStringLiteral("%"):QString::number(value/10.0,'f',1)+QStringLiteral("°"));update();
    });
    connect(pole,&QComboBox::currentIndexChanged,dialog,[=,this](int index){
        if(!cylindrical)return;
        poleStretch_=(index==0?1.f:-1.f)*slider->value()/100.f;
        if(index==0)showZenith();else showNadir();
        update();
    });
    connect(buttons,&QDialogButtonBox::accepted,dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
    connect(dialog,&QDialog::finished,this,[=,this](int decision){
        float shift=poleStretch_;const float cap=poleCylinderExtent_;const bool opening=poleOpening_;poleStretchPreview_=false;poleCylinder_=false;
        if(decision==QDialog::Accepted && doc==documentId_ && rev==revision_ && std::abs(shift)>0.00001f){
            QImage result;
            // Render into a separate framebuffer; never sample the render target.
            if(isValid() && context()){
                makeCurrent();
                GLint maxSize=0,oldFbo=0,oldViewport[4]={};
                glGetIntegerv(GL_MAX_TEXTURE_SIZE,&maxSize);
                glGetIntegerv(GL_FRAMEBUFFER_BINDING,&oldFbo);
                glGetIntegerv(GL_VIEWPORT,oldViewport);
                if(original.width()<=maxSize && original.height()<=maxSize){
                    QOpenGLShaderProgram program;
                    const char *vs=R"(#version 330 core
out vec2 uv;
void main(){
    vec2 p=vec2((gl_VertexID==1)?3.0:-1.0,(gl_VertexID==2)?3.0:-1.0);
    uv=p*0.5+0.5;gl_Position=vec4(p,0,1);
})";
                    const char *fs=R"(#version 330 core
in vec2 uv;out vec4 color;
uniform sampler2D sourceImage;uniform float shift;uniform bool cylindrical;uniform float extent;uniform bool opening;
float polarMap(float v,float shift,float extent){
    float d=shift>=0.0?v:1.0-v;
    if(d>=extent)return v;
    float t=d/extent;
    float q=t+(opening?-0.98:2.0)*abs(shift)*t*(1.0-t)*(1.0-t);
    return shift>=0.0?q*extent:1.0-q*extent;
}
void main(){
    float v=cylindrical?polarMap(uv.y,shift,extent):uv.y+shift;
    color=(v<0.0||v>1.0)?vec4(30.0/255.0,30.0/255.0,30.0/255.0,1):texture(sourceImage,vec2(uv.x,v));
})";
                    if(program.addShaderFromSourceCode(QOpenGLShader::Vertex,vs)&&
                       program.addShaderFromSourceCode(QOpenGLShader::Fragment,fs)&&program.link()){
                        glActiveTexture(GL_TEXTURE0);uploadTexture();
                        QOpenGLFramebufferObject fbo(original.size(),QOpenGLFramebufferObject::NoAttachment,GL_TEXTURE_2D,GL_RGBA8);
                        if(fbo.isValid()&&fbo.bind()){
                            GLboolean depth=glIsEnabled(GL_DEPTH_TEST),blend=glIsEnabled(GL_BLEND),scissor=glIsEnabled(GL_SCISSOR_TEST);
                            glDisable(GL_DEPTH_TEST);glDisable(GL_BLEND);glDisable(GL_SCISSOR_TEST);
                            glViewport(0,0,original.width(),original.height());
                            QOpenGLVertexArrayObject vao;vao.create();vao.bind();
                            program.bind();glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,texture_);
                            program.setUniformValue("sourceImage",0);program.setUniformValue("shift",shift);
                            program.setUniformValue("opening",opening);program.setUniformValue("cylindrical",cylindrical);program.setUniformValue("extent",cap);
                            glDrawArrays(GL_TRIANGLES,0,3);
                            result=QImage(original.size(),QImage::Format_RGBA8888);
                            if(!result.isNull()){
                                glPixelStorei(GL_PACK_ALIGNMENT,1);
                                glReadPixels(0,0,result.width(),result.height(),GL_RGBA,GL_UNSIGNED_BYTE,result.bits());
                                if(glGetError()!=GL_NO_ERROR)result=QImage();
                            }
                            program.release();vao.release();
                            if(depth)glEnable(GL_DEPTH_TEST);if(blend)glEnable(GL_BLEND);if(scissor)glEnable(GL_SCISSOR_TEST);
                        }
                    }
                }
                glBindFramebuffer(GL_FRAMEBUFFER,GLuint(oldFbo));
                glViewport(oldViewport[0],oldViewport[1],oldViewport[2],oldViewport[3]);
                doneCurrent();
            }
            const bool gpuDone=!result.isNull();
            if(!gpuDone){
                result=QImage(original.size(),QImage::Format_RGBA8888);
                if(!result.isNull()){
                    result.fill(QColor(30,30,30));
                    for(int y=0;y<result.height();++y){
                        float v=(y+0.5f)/result.height();
                        if(cylindrical){float d=shift>=0?v:1-v;if(d<cap){float t=d/cap;float q=t+(opening?-0.98f:2.0f)*std::abs(shift)*t*(1-t)*(1-t);v=shift>=0?q*cap:1-q*cap;}}else v+=shift;
                        if(v<0||v>1)continue;
                        for(int x=0;x<result.width();++x){
                            float lon=((x+0.5f)/result.width()*2-1)*PI;
                            result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,sphereDir(lon,(0.5f-v)*PI))));
                        }
                    }
                }
            }
            if(!result.isNull()){
                emit statusMessage(gpuDone?tr("Натяжение: OpenGL"):tr("Натяжение: резервный CPU"));
                pushUndo();
                editLayer_=result;composite_=result;fullTextureDirty_=true;
                revision_=nextRevision_++;setModified(revision_!=savedRevision_);
                clearAiSelection();clearDiagnostics();
            }
        }
        update();
    });
    dialog->show();
}

void SphereView::convertProjection(){
    if(!hasImage()||projectionPreview_||levelPreview_||poleStretchPreview_||gradingPreview_)return;
    setMode(Mode::Navigate);showHorizon();
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    QDialog dialog(this);dialog.setWindowTitle(tr("Преобразование проекции в сферическую"));
    auto *layout=new QFormLayout(&dialog);
    auto *type=new QComboBox(&dialog);
    type->addItems({tr("Цилиндрическая (тангенс)"),tr("Сферическая (линейная)"),tr("Псевдосферическая (степенная)")});
    layout->addRow(tr("Исходная проекция"),type);
    auto *top=new QSpinBox(&dialog);auto *bottom=new QSpinBox(&dialog);
    for(auto *spin:{top,bottom}){spin->setRange(5,89);spin->setValue(60);spin->setSuffix(QStringLiteral("°"));}
    layout->addRow(tr("Угол выше горизонта"),top);layout->addRow(tr("Угол ниже горизонта"),bottom);
    auto *horizon=new QSpinBox(&dialog);horizon->setRange(1,99);horizon->setValue(60);horizon->setSuffix(QStringLiteral("%"));
    layout->addRow(tr("Горизонт исходника от верха"),horizon);
    auto *curve=new QDoubleSpinBox(&dialog);curve->setRange(0.2,5.0);curve->setSingleStep(0.1);curve->setValue(1.0);
    layout->addRow(tr("Кривая псевдосферы"),curve);
    auto *fill=new QCheckBox(tr("Заполнять отсутствующие полюса краевыми пикселями"),&dialog);layout->addRow(fill);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    auto sync=[&](){
        projectionType_=type->currentIndex();
        top->setMaximum(projectionType_==0?89:90);bottom->setMaximum(projectionType_==0?89:90);
        projectionTop_=top->value();projectionBottom_=bottom->value();
        projectionHorizon_=horizon->value()/100.f;projectionCurve_=float(curve->value());
        projectionFill_=fill->isChecked();curve->setEnabled(projectionType_==2);update();
    };
    connect(type,&QComboBox::currentIndexChanged,&dialog,[&](int){sync();});
    for(auto *spin:{top,bottom,horizon})connect(spin,&QSpinBox::valueChanged,&dialog,[&](int){sync();});
    connect(curve,&QDoubleSpinBox::valueChanged,&dialog,[&](double){sync();});
    connect(fill,&QCheckBox::toggled,&dialog,[&](bool){sync();});
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    projectionPreview_=true;sync();
    const int decision=dialog.exec();projectionPreview_=false;
    if(decision==QDialog::Accepted&&doc==documentId_&&rev==revision_){
        QImage result(original.size(),QImage::Format_RGBA8888);
        if(!result.isNull()){
            result.fill(QColor(31,31,31));
            const int w=result.width(),h=result.height();
            for(int y=0;y<h;++y){
                const double lat=(0.5-(y+0.5)/h)*180.0;
                const double limit=lat>=0?projectionTop_:projectionBottom_;
                if(std::abs(lat)>limit&&!projectionFill_)continue;
                const double a=std::min(std::abs(lat),limit);
                double t=projectionType_==0?std::tan(a*PI/180.0)/std::tan(limit*PI/180.0):a/limit;
                if(projectionType_==2)t=std::pow(t,projectionCurve_);
                const double v=lat>=0?projectionHorizon_*(1-t):projectionHorizon_+(1-projectionHorizon_)*t;
                const double sy=std::clamp(v*h-0.5,0.0,double(h-1));
                const int y0=int(sy),y1=std::min(h-1,y0+1);
                const double f=sy-y0;
                const uchar *a0=original.constScanLine(y0),*a1=original.constScanLine(y1);
                uchar *dst=result.scanLine(y);
                for(int x=0;x<w*4;++x)dst[x]=uchar(std::lround(a0[x]*(1-f)+a1[x]*f));
            }
            pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;
            revision_=nextRevision_++;setModified(revision_!=savedRevision_);
            clearAiSelection();clearDiagnostics();
            emit statusMessage(tr("Преобразование проекции завершено"));
        }
    }
    update();
}

void SphereView::colorGrading(){
    if(!hasImage()||levelPreview_||poleStretchPreview_||gradingPreview_)return;
    const QImage original=composite_,mask=aiMask_;
    const bool selected=hasAiSelection_&&!mask.isNull();
    ++selectionRequest_;
    QDialog dialog(this);dialog.setWindowTitle(tr("Цветокоррекция и уровни"));
    auto *layout=new QFormLayout(&dialog);
    auto *scope=new QCheckBox(tr("Только выделенная область"),&dialog);
    scope->setEnabled(selected);scope->setChecked(selected);layout->addRow(scope);
    auto *preset=new QComboBox(&dialog);
    preset->addItems({tr("Нейтральный"),tr("Естественный"),tr("HDR-стиль"),tr("Тёплый"),tr("Холодный"),tr("Кино"),tr("Зимний"),tr("Винтаж"),tr("Чёрно-белый")});
    layout->addRow(tr("Пресет"),preset);
    auto *hist=new QLabel(&dialog);hist->setMinimumSize(256,85);layout->addRow(hist);
    QSlider *sl[17];
    const QString names[]={tr("Чёрная точка"),tr("Белая точка"),tr("Гамма ×100"),tr("Яркость"),tr("Контраст"),tr("Насыщенность"),tr("Температура"),tr("Красный"),tr("Зелёный"),tr("Синий"),tr("Тени"),tr("Света"),tr("HDR — восстановление тонов"),tr("Локальный контраст"),tr("Dehaze — удаление дымки"),tr("Clarity — объём и средние детали"),tr("Texture — мелкая фактура")};
    const int defaults[]={0,255,100,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    for(int i=0;i<17;++i){
        sl[i]=new QSlider(Qt::Horizontal,&dialog);
        sl[i]->setRange(i<2?0:i==2?10:-100,i<2?255:i==2?300:100);
        sl[i]->setValue(defaults[i]);
        if(i==12)sl[i]->setToolTip(tr("Сжимает светлые тона и мягко поднимает детали в тенях."));
        if(i==13)sl[i]->setToolTip(tr("Усиливает локальные детали без сильного изменения общего контраста."));
        if(i==14)sl[i]->setToolTip(tr("Убирает воздушную дымку и повышает видимость дальних объектов."));
        if(i==15)sl[i]->setToolTip(tr("Подчёркивает объём и контраст средних деталей."));
        if(i==16)sl[i]->setToolTip(tr("Усиливает мелкую фактуру поверхностей."));
        layout->addRow(names[i],sl[i]);
    }
    auto *autoButton=new QPushButton(tr("Автоуровни"),&dialog);layout->addRow(autoButton);
    auto *reset=new QPushButton(tr("Сбросить"),&dialog);layout->addRow(reset);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    std::array<double,256> bins{};
    auto histogram=[&]{
        bins.fill(0);
        const int step=std::max(1,original.width()/2048);
        for(int y=0;y<original.height();y+=step){
            double area=std::sin(PI*(y+0.5)/original.height());
            for(int x=0;x<original.width();x+=step){
                double w=area*(scope->isChecked()?mask.constScanLine(y)[x]/255.0:1.0);
                auto c=original.pixelColor(x,y);
                int l=qBound(0,qRound(0.2126*c.red()+0.7152*c.green()+0.0722*c.blue()),255);
                bins[l]+=w;
            }
        }
        QPixmap pm(256,85);pm.fill(QColor(35,35,35));QPainter p(&pm);
        p.setPen(QColor(180,200,220));double peak=*std::max_element(bins.begin(),bins.end());
        if(peak>0)for(int x=0;x<256;++x)p.drawLine(x,84,x,84-int(80*std::sqrt(bins[x]/peak)));
        p.end();hist->setPixmap(pm);
    };
    auto values=[&]{
        grading_[0]=sl[0]->value()/255.f;
        grading_[1]=std::max(sl[0]->value()+1,sl[1]->value())/255.f;
        for(int i=2;i<12;++i)grading_[i]=sl[i]->value()/100.f;
        grading_[12]=sl[12]->value()/100.f;
        grading_[13]=sl[13]->value()/100.f;
        grading_[14]=sl[14]->value()/100.f;
        grading_[15]=sl[15]->value()/100.f;
        grading_[16]=sl[16]->value()/100.f;
        gradingMasked_=scope->isChecked();
    };
    auto render=[&]{
        QImage out=original;
        for(int y=0;y<out.height();++y)for(int x=0;x<out.width();++x){
            float w=gradingMasked_?mask.constScanLine(y)[x]/255.f:1.f;if(w<=0)continue;
            auto c=original.pixelColor(x,y);float rgb[]={float(c.redF()),float(c.greenF()),float(c.blueF())},z[3];
            for(int k=0;k<3;++k)z[k]=std::pow(std::clamp((rgb[k]-grading_[0])/std::max(0.004f,grading_[1]-grading_[0]),0.f,1.f),1.f/grading_[2]);
            float l=.2126f*z[0]+.7152f*z[1]+.0722f*z[2];
            for(int k=0;k<3;++k){
                z[k]=(z[k]-l)*(1+grading_[5])+l;
                z[k]=(z[k]-.5f)*(1+grading_[4])+.5f+grading_[3]*.25f;
                z[k]+=grading_[7+k]*.2f+grading_[6]*.12f*(1-k)+grading_[10]*.35f*(1-l)*(1-l)+grading_[11]*.35f*l*l;
                z[k]=rgb[k]+w*(std::clamp(z[k],0.f,1.f)-rgb[k]);
            }
            out.setPixelColor(x,y,QColor::fromRgbF(z[0],z[1],z[2],c.alphaF()));
        }
        return out;
    };
    const bool gpu=isValid()&&shader_&&shader_->isLinked();
    auto preview=[&]{values();gradingPreview_=gpu&&!before->isChecked();if(!gpu){composite_=before->isChecked()?original:render();fullTextureDirty_=true;}update();};
    auto applyPreset=[&](int n){
        const int presets[9][12]={
            {0,255,100,0,0,0,0,0,0,0,0,0},
            {3,250,105,0,8,8,0,0,0,0,5,-3},
            {0,255,105,0,18,18,0,0,0,0,40,-25},
            {0,255,105,0,5,10,35,5,0,0,0,0},
            {0,255,100,0,8,5,-35,0,0,5,0,0},
            {5,250,95,0,18,-15,-10,8,0,8,12,-10},
            {0,250,110,5,5,-12,-25,0,0,5,5,0},
            {0,255,110,0,-20,-35,25,8,3,-5,10,-5},
            {0,255,100,0,10,-100,0,0,0,0,0,0}};
        for(int i=0;i<12;++i){QSignalBlocker b(sl[i]);sl[i]->setValue(presets[n][i]);}preview();
    };
    for(auto *s:sl)connect(s,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(preset,&QComboBox::currentIndexChanged,&dialog,[&](int n){applyPreset(n);});
    connect(reset,&QPushButton::clicked,&dialog,[&]{QSignalBlocker b(preset);preset->setCurrentIndex(0);applyPreset(0);});
    connect(scope,&QCheckBox::toggled,&dialog,[&](bool){histogram();preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(autoButton,&QPushButton::clicked,&dialog,[&]{
        double total=0;for(double b:bins)total+=b;if(total<=0)return;
        int lo=0,hi=255;double sum=0;
        while(lo<255&&sum+bins[lo]<total*.005)sum+=bins[lo++];
        sum=0;while(hi>0&&sum+bins[hi]<total*.005)sum+=bins[hi--];
        if(hi-lo<4)return;
        {QSignalBlocker a(sl[0]),b(sl[1]),c(sl[2]);sl[0]->setValue(lo);sl[1]->setValue(hi);sl[2]->setValue(100);}preview();
    });
    hasAiSelection_=false;histogram();preview();
    int decision=dialog.exec();gradingPreview_=false;values();
    composite_=original;hasAiSelection_=selected;fullTextureDirty_=true;
    if(decision==QDialog::Accepted){
        QImage result;
        GpuImageProcessor::GpuImageProcessor::Grade gpuGrade;
        gpuGrade.blackPoint=grading_[0];
        gpuGrade.whitePoint=grading_[1];
        gpuGrade.gamma=grading_[2];
        gpuGrade.brightness=grading_[3];
        gpuGrade.contrast=grading_[4];
        gpuGrade.saturation=grading_[5];
        gpuGrade.temperature=grading_[6];
        gpuGrade.red=grading_[7];
        gpuGrade.green=grading_[8];
        gpuGrade.blue=grading_[9];
        gpuGrade.shadows=grading_[10];
        gpuGrade.highlights=grading_[11];
        gpuGrade.hdrStrength=grading_[12];
        gpuGrade.localContrast=grading_[13];
        gpuGrade.dehaze=grading_[14];
        gpuGrade.clarity=grading_[15];
        gpuGrade.texture=grading_[16];
        QString gpuError;
        bool gpuApplied=false;
        if(context() && isValid()){
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(original,mask,gradingMasked_,
                gpuGrade,&result,&gpuError,2048);
            doneCurrent();
        }else gpuError=tr("OpenGL-контекст недоступен.");
        if(!gpuApplied){
            result=render();
            const float hdr=grading_[12],local=grading_[13];
            const float dehaze=grading_[14],clarity=grading_[15],texture=grading_[16];
            if(hdr!=0.f||local!=0.f||dehaze!=0.f||clarity!=0.f||texture!=0.f){
                for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
                    const float weight=gradingMasked_?mask.constScanLine(y)[x]/255.f:1.f;
                    if(weight<=0.f)continue;
                    const QColor c=result.pixelColor(x,y);
                    const float rgb[3]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                    const float lum=.2126f*rgb[0]+.7152f*rgb[1]+.0722f*rgb[2];
                    float localLum=0.f;
                    const QPoint samples[4]={{(x+1)%result.width(),y},{(x+result.width()-1)%result.width(),y},
                        {x,std::max(0,y-1)},{x,std::min(result.height()-1,y+1)}};
                    for(const QPoint &p:samples){
                        const QColor n=original.pixelColor(p);
                        localLum+=.25f*(.2126f*n.redF()+.7152f*n.greenF()+.0722f*n.blueF());
                    }
                    const float hdrLum=lum/(1.f+std::max(0.f,hdr)*lum*1.5f);
                    const float scale=hdrLum/std::max(.001f,lum);
                    const float detail=lum-localLum;
                    float out[3];
                    for(int k=0;k<3;++k){
                        float target=rgb[k]*(1.f+hdr*(scale-1.f))+hdr*.06f+(lum-localLum)*local*2.f;
                        target+=(rgb[k]-.5f)*dehaze*.55f-detail*dehaze*.35f;
                        target+=detail*clarity*2.2f;
                        target+=(rgb[k]-lum)*texture*.32f+detail*texture*1.4f;
                        out[k]=std::clamp(rgb[k]+weight*(std::clamp(target,0.f,1.f)-rgb[k]),0.f,1.f);
                    }
                    result.setPixelColor(x,y,QColor::fromRgbF(out[0],out[1],out[2],c.alphaF()));
                }
            }
            emit statusMessage(tr("GPU-обработка недоступна — применён CPU-режим: %1").arg(gpuError));
        }else{
            emit statusMessage(tr("Цветокоррекция обработана на GPU тайлами 2048×2048."));
        }
        if(result!=original){pushUndo();editLayer_=result;composite_=result;revision_=nextRevision_++;setModified(revision_!=savedRevision_);clearDiagnostics();}
    }
    update();
}

void SphereView::panoramaAutoCorrection(){
    if(!hasImage()||gradingPreview_||levelPreview_||poleStretchPreview_)return;
    const QImage original=composite_;
    QDialog dialog(this);dialog.setWindowTitle(tr("Автокоррекция панорамы"));
    auto *layout=new QFormLayout(&dialog);
    auto *illumination=new QCheckBox(tr("Автобаланс освещения по секторам сферы"),&dialog);illumination->setChecked(true);
    auto *seam=new QCheckBox(tr("Выравнивание цвета шва 0°/360°"),&dialog);seam->setChecked(true);
    auto *white=new QCheckBox(tr("Автоматический баланс белого"),&dialog);white->setChecked(true);
    auto *strength=new QSlider(Qt::Horizontal,&dialog);strength->setRange(0,100);strength->setValue(70);
    layout->addRow(illumination);layout->addRow(seam);layout->addRow(white);layout->addRow(tr("Сила коррекции"),strength);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const int w=original.width(),h=original.height();
    double sectorSum[16]={},sectorWeight[16]={},rgbSum[3]={},edgeL[3]={},edgeR[3]={};
    const int sx=std::max(1,w/2048),sy=std::max(1,h/512),edgeWidth=std::max(1,w/100);
    for(int y=0;y<h;y+=sy)for(int x=0;x<w;x+=sx){
        auto c=original.pixelColor(x,y);double area=std::sin(PI*(y+0.5)/h);
        int k=std::min(15,x*16/w);double lum=.2126*c.redF()+.7152*c.greenF()+.0722*c.blueF();
        sectorSum[k]+=lum*area;sectorWeight[k]+=area;
        for(int ch=0;ch<3;++ch)rgbSum[ch]+=(ch==0?c.redF():ch==1?c.greenF():c.blueF())*area;
        if(x<edgeWidth||x>=w-edgeWidth)for(int ch=0;ch<3;++ch){
            double v=ch==0?c.redF():ch==1?c.greenF():c.blueF();
            if(x<edgeWidth)edgeL[ch]+=v*area;else edgeR[ch]+=v*area;
        }
    }
    double global=0,totalWeight=0;
    for(int k=0;k<16;++k){global+=sectorSum[k];totalWeight+=sectorWeight[k];}
    global/=std::max(1.0,totalWeight);
    double avg=(rgbSum[0]+rgbSum[1]+rgbSum[2])/3.0;
    float wb[3],seamDelta[3];
    for(int ch=0;ch<3;++ch){
        wb[ch]=float(std::clamp(avg/std::max(.03,rgbSum[ch]/std::max(1.0,totalWeight)),.75,1.33));
        seamDelta[ch]=float(std::clamp((edgeL[ch]-edgeR[ch])/(2.0*std::max(1.0,edgeWidth*double(h)/sy)),-.12,.12));
        panoramaCorrection_[ch]=1;
        panoramaCorrection_[20+ch]=0;
    }
    for(int k=0;k<16;++k){
        double mean=sectorSum[k]/std::max(1.0,sectorWeight[k]);
        panoramaCorrection_[3+k]=float(std::clamp(global/std::max(.04,mean),.75,1.33));
    }
    panoramaCorrection_[19]=.035f;
    auto updateParams=[&]{
        float amount=strength->value()/100.f;
        for(int ch=0;ch<3;++ch){
            panoramaCorrection_[ch]=white->isChecked()?1+(wb[ch]-1)*amount:1;
            panoramaCorrection_[20+ch]=seam->isChecked()?seamDelta[ch]*amount:0;
        }
        for(int k=0;k<16;++k)if(!illumination->isChecked())panoramaCorrection_[3+k]=1;
        else panoramaCorrection_[3+k]=1+(float(std::clamp(global/std::max(.04,sectorSum[k]/std::max(1.0,sectorWeight[k])),.75,1.33))-1)*amount;
        panoramaCorrectionPreview_=!before->isChecked();
        update();
    };
    const bool gpu=isValid()&&shader_&&shader_->isLinked();
    auto preview=[&]{updateParams();if(!gpu)emit statusMessage(tr("GPU-предпросмотр недоступен; используйте CPU-режим."));};
    connect(illumination,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(seam,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(white,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(strength,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    preview();
    int decision=dialog.exec();updateParams();panoramaCorrectionPreview_=false;
    if(decision==QDialog::Accepted){
        QImage result;
        GpuImageProcessor::GpuImageProcessor::Grade grade;
        grade.panoramaAutoCorrection=true;
        grade.whiteBalance[0]=panoramaCorrection_[0];
        grade.whiteBalance[1]=panoramaCorrection_[1];
        grade.whiteBalance[2]=panoramaCorrection_[2];
        for(int k=0;k<16;++k)grade.sectorIllumination[k]=panoramaCorrection_[3+k];
        grade.seamDelta[0]=panoramaCorrection_[20];
        grade.seamDelta[1]=panoramaCorrection_[21];
        grade.seamDelta[2]=panoramaCorrection_[22];
        grade.seamWidth=panoramaCorrection_[19];
        QString gpuError;
        bool gpuApplied=false;
        if(context()&&isValid()){
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(
                original,QImage(),false,grade,&result,&gpuError,2048);
            doneCurrent();
        }else gpuError=tr("OpenGL-контекст недоступен.");
        if(!gpuApplied){
            result=QImage(original.size(),QImage::Format_RGBA8888);
            for(int y=0;y<h;++y)for(int x=0;x<w;++x){
                auto c=original.pixelColor(x,y);float u=(x+.5f)/w,sector=u*16;
                int k=int(sector)%16;float f=sector-k;
                float illum=panoramaCorrection_[3+k]*(1-f)+panoramaCorrection_[3+(k+1)%16]*f;
                float edge=std::max(0.f,1.f-float(std::min(u,1-u))/.035f);
                float rgb[3]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                for(int ch=0;ch<3;++ch)rgb[ch]=std::clamp(rgb[ch]*panoramaCorrection_[ch]*illum+panoramaCorrection_[20+ch]*edge,0.f,1.f);
                result.setPixelColor(x,y,QColor::fromRgbF(rgb[0],rgb[1],rgb[2],c.alphaF()));
            }
            emit statusMessage(tr("Автокоррекция панорамы: CPU-режим (%1)").arg(gpuError));
        }else emit statusMessage(tr("Автокоррекция панорамы обработана на GPU тайлами."));
        if(result!=original){pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;revision_=nextRevision_++;setModified(revision_!=savedRevision_);clearDiagnostics();}
    }
    update();
}

void SphereView::sphericalGradient(){
    if(!hasImage()||gradientPreview_||gradingPreview_||levelPreview_||poleStretchPreview_)return;
    QDialog dialog(this);dialog.setWindowTitle(tr("Сферический градиент"));
    auto *layout=new QFormLayout(&dialog);
    auto *mode=new QComboBox(&dialog);
    mode->addItems({tr("Радиальный от точки на сфере"),tr("По высоте — зенит / надир")});
    layout->addRow(tr("Тип градиента"),mode);
    auto *pick=new QPushButton(tr("Указать центр на сфере"),&dialog);
    auto *centerLabel=new QLabel(tr("Центр: зенит (по умолчанию)"),&dialog);
    layout->addRow(pick);layout->addRow(centerLabel);
    auto *inner=new QSlider(Qt::Horizontal,&dialog);inner->setRange(0,100);inner->setValue(15);
    auto *outer=new QSlider(Qt::Horizontal,&dialog);outer->setRange(1,100);outer->setValue(80);
    auto *strength=new QSlider(Qt::Horizontal,&dialog);strength->setRange(-100,100);strength->setValue(0);
    auto *warmth=new QSlider(Qt::Horizontal,&dialog);warmth->setRange(-100,100);warmth->setValue(0);
    layout->addRow(tr("Радиус начала перехода"),inner);
    layout->addRow(tr("Ширина / радиус окончания"),outer);
    layout->addRow(tr("Осветление / затемнение"),strength);
    layout->addRow(tr("Холодный / тёплый оттенок"),warmth);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const QVector3D oldCenter=gradientCenter_;
    gradientPreview_=true;gradientPicking_=false;
    auto refresh=[&]{
        gradientLatitude_=mode->currentIndex()==1;
        gradientInner_=inner->value()/100.f;
        gradientOuter_=std::max(gradientInner_+.01f,outer->value()/100.f);
        gradientStrength_=strength->value()/100.f;
        gradientWarmth_=warmth->value()/100.f;
        gradientPreview_=!before->isChecked();
        update();
    };
    connect(mode,qOverload<int>(&QComboBox::currentIndexChanged),&dialog,[&](int){refresh();});
    for(auto *slider:{inner,outer,strength,warmth})connect(slider,&QSlider::valueChanged,&dialog,[&](int){refresh();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){refresh();});
    connect(pick,&QPushButton::clicked,&dialog,[&]{
        gradientPicking_=true;centerLabel->setText(tr("Щёлкните по нужной точке на сфере…"));
        dialog.hide();
        emit statusMessage(tr("Выберите центр градиента щелчком по сфере."));
    });
    connect(this,&SphereView::gradientCenterPicked,&dialog,[&]{
        centerLabel->setText(tr("Центр выбран: %1°, %2°")
            .arg(std::atan2(gradientCenter_.x(),-gradientCenter_.z())/rad,0,'f',1)
            .arg(std::asin(clampf(gradientCenter_.y(),-1,1))/rad,0,'f',1));
        dialog.show();
    });
    refresh();
    int decision=dialog.exec();
    gradientPicking_=false;gradientPreview_=false;
    if(decision==QDialog::Accepted){
        const QImage original=composite_;
        QImage result;
        GpuImageProcessor::GpuImageProcessor::Grade grade;
        grade.sphericalGradient=true;
        grade.gradientByLatitude=gradientLatitude_;
        grade.gradientCenterX=gradientCenter_.x();
        grade.gradientCenterY=gradientCenter_.y();
        grade.gradientCenterZ=gradientCenter_.z();
        grade.gradientInner=gradientInner_;
        grade.gradientOuter=gradientOuter_;
        grade.gradientStrength=gradientStrength_;
        grade.gradientWarmth=gradientWarmth_;
        QString gpuError;
        bool gpuApplied=false;
        if(context()&&isValid()){
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(
                original,QImage(),false,grade,&result,&gpuError,2048);
            doneCurrent();
        }else gpuError=tr("OpenGL-контекст недоступен.");
        if(!gpuApplied){
            const int w=original.width(),h=original.height();
            result=QImage(original.size(),QImage::Format_RGBA8888);
            for(int y=0;y<h;++y){
                float latitude=(.5f-(y+.5f)/h)*PI;
                for(int x=0;x<w;++x){
                    float longitude=((x+.5f)/w*2-1)*PI;
                    QVector3D d(std::cos(latitude)*std::sin(longitude),std::sin(latitude),-std::cos(latitude)*std::cos(longitude));
                    float coord=gradientLatitude_?(1-d.y())*.5f:std::acos(clampf(QVector3D::dotProduct(d,gradientCenter_),-1,1))/PI;
                    float mask=1.f;
                    if(coord>gradientInner_){
                        float t=clampf((coord-gradientInner_)/std::max(.001f,gradientOuter_-gradientInner_),0,1);
                        mask=1.f-(t*t*(3-2*t));
                    }
                    QColor c=original.pixelColor(x,y);
                    float rgb[3]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                    for(int ch=0;ch<3;++ch){
                        float tint=ch==0?gradientWarmth_*.20f:ch==2?-gradientWarmth_*.20f:0.f;
                        float target=std::clamp(rgb[ch]+tint+(rgb[ch]-.5f)*gradientStrength_,0.f,1.f);
                        rgb[ch]=rgb[ch]+(target-rgb[ch])*mask;
                    }
                    result.setPixelColor(x,y,QColor::fromRgbF(rgb[0],rgb[1],rgb[2],c.alphaF()));
                }
            }
            emit statusMessage(tr("Сферический градиент: CPU-режим (%1)").arg(gpuError));
        }else emit statusMessage(tr("Сферический градиент обработан на GPU тайлами 2048×2048."));
        if(result!=original){pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;revision_=nextRevision_++;setModified(revision_!=savedRevision_);clearDiagnostics();}
    }else gradientCenter_=oldCenter;
    update();
}

void SphereView::architecturalCorrection(){
    if(!hasImage()||architecturePicking_||levelPreview_)return;
    setMode(Mode::Navigate);
    showHorizon();
    architectureGuidePoints_.clear();
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Архитектурная коррекция — вертикали"));
    auto *layout=new QFormLayout(&dialog);
    auto *hint=new QLabel(tr("Выберите две точки на одной вертикальной линии здания. Лучше брать длинное ребро колонны, стены или дверного проёма."),&dialog);
    hint->setWordWrap(true);layout->addRow(hint);
    auto *pick=new QPushButton(tr("Указать вертикальную линию на сфере"),&dialog);
    auto *pointsLabel=new QLabel(tr("Точки не выбраны"),&dialog);
    layout->addRow(pick);layout->addRow(pointsLabel);
    auto *strength=new QSlider(Qt::Horizontal,&dialog);strength->setRange(0,100);strength->setValue(100);
    layout->addRow(tr("Сила коррекции"),strength);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    QQuaternion correction;
    bool hasCorrection=false;
    auto preview=[&]{
        if(!hasCorrection||before->isChecked()){levelPreview_=false;update();return;}
        levelRotation_=QQuaternion::slerp(QQuaternion(),correction,strength->value()/100.f);
        levelPreview_=true;update();
    };
    connect(pick,&QPushButton::clicked,&dialog,[&]{
        architectureGuidePoints_.clear();architecturePicking_=true;
        pointsLabel->setText(tr("Щёлкните первую, затем вторую точку одной вертикали."));
        dialog.hide();
        emit statusMessage(tr("Выберите две точки на одной вертикали здания."));
    });
    connect(this,&SphereView::architectureGuidePointPicked,&dialog,[&]{
        if(architectureGuidePoints_.size()<2)return;
        const QVector3D a=architectureGuidePoints_[0],b=architectureGuidePoints_[1];
        QVector3D normal=QVector3D::crossProduct(a,b);
        const float separation=std::acos(clampf(QVector3D::dotProduct(a,b),-1.f,1.f));
        if(normal.length()<0.02f||separation<3.f*rad||separation>150.f*rad){
            architectureGuidePoints_.clear();
            pointsLabel->setText(tr("Точки слишком близко или почти противоположны. Выберите заново."));
            dialog.show();return;
        }
        normal.normalize();
        QVector3D horizontal(normal.x(),0.f,normal.z());
        if(horizontal.length()<0.02f){
            pointsLabel->setText(tr("Эта линия уже близка к вертикальной. Можно выбрать другую."));
            architectureGuidePoints_.clear();dialog.show();return;
        }
        horizontal.normalize();
        correction=QQuaternion::rotationTo(horizontal,normal);
        hasCorrection=true;
        pointsLabel->setText(tr("Вертикаль определена. Можно менять силу коррекции."));
        dialog.show();preview();
    });
    connect(strength,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const int decision=dialog.exec();
    architecturePicking_=false;levelPreview_=false;
    if(doc==documentId_&&rev==revision_&&decision==QDialog::Accepted&&hasCorrection&&strength->value()>0){
        const QQuaternion applied=QQuaternion::slerp(QQuaternion(),correction,strength->value()/100.f);
        QImage result(original.size(),QImage::Format_RGBA8888);
        if(!result.isNull()){
            for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
                const QVector3D direction=SphericalRaster::pixelDirection(x,y,result.width(),result.height());
                result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,applied.rotatedVector(direction))));
            }
            if(result!=original){
                pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;
                revision_=nextRevision_++;setModified(revision_!=savedRevision_);
                clearAiSelection();clearDiagnostics();resetMesh();resetLine();
                emit statusMessage(tr("Архитектурная вертикаль выровнена. Ctrl+Z — отменить."));
            }
        }
    }
    architectureGuidePoints_.clear();update();
}void SphereView::setObjectTransform(float scale,float rotationDegrees,bool flipH,bool flipV){
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    auto &layer=extraLayers_[selectedExtraLayer_];if(layer.originalImage.isNull())layer.originalImage=layer.image;
    pushUndo();layer.scale=std::clamp(scale,0.1f,5.f);layer.rotation=rotationDegrees;layer.flipH=flipH;layer.flipV=flipV;
    QImage source=layer.originalImage.mirrored(flipH,flipV);
    QImage transformed(source.size(),QImage::Format_RGBA8888);transformed.fill(Qt::transparent);
    QTransform tr;tr.translate(source.width()/2.0,source.height()/2.0);tr.rotate(rotationDegrees);tr.scale(layer.scale,layer.scale);tr.translate(-source.width()/2.0,-source.height()/2.0);
    QPainter painter(&transformed);painter.setRenderHint(QPainter::SmoothPixmapTransform);painter.setTransform(tr);painter.drawImage(0,0,source);painter.end();
    if(layer.offsetX||layer.offsetY){QImage moved(transformed.size(),QImage::Format_RGBA8888);moved.fill(Qt::transparent);
        for(int y=0;y<moved.height();++y){int sy=y-layer.offsetY;if(sy<0||sy>=moved.height())continue;const auto *src=transformed.constScanLine(sy);auto *dst=moved.scanLine(y);for(int x=0;x<moved.width();++x){int sx=(x-layer.offsetX)%moved.width();if(sx<0)sx+=moved.width();std::memcpy(dst+x*4,src+sx*4,4);}}transformed=std::move(moved);}
    layer.image=std::move(transformed);revision_=nextRevision_++;refreshComposite();
}
void SphereView::setLayerTransformMode(bool enabled){setMode(enabled?Mode::ObjectSelect:Mode::Navigate);update();}
void SphereView::restoreSelectedObject(){
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    auto &layer=extraLayers_[selectedExtraLayer_];if(layer.originalImage.isNull())return;
    pushUndo();layer.image=layer.originalImage;layer.offsetX=layer.offsetY=0;layer.scale=1.f;layer.rotation=0.f;layer.flipH=layer.flipV=false;
    revision_=nextRevision_++;refreshComposite();
}
void SphereView::removeSelectedLayer() {
    if(selectedExtraLayer_<0||selectedExtraLayer_>=extraLayers_.size())return;
    pushUndo();extraLayers_.removeAt(selectedExtraLayer_);selectedExtraLayer_=-1;revision_=nextRevision_++;refreshComposite();
}
void SphereView::refreshComposite() {
    if(baseLayerVisible_ && editLayerVisible_ && editLayerOpacity_==100) {
        SphericalRaster::recompose(composite_, baseImage_, editLayer_);
    } else {
        composite_=QImage(baseImage_.size(),QImage::Format_RGBA8888);
        composite_.fill(Qt::transparent);
        for(int y=0;y<composite_.height();++y){
            auto *dst=composite_.scanLine(y);
            const auto *base=baseImage_.constScanLine(y);
            const auto *layer=editLayer_.constScanLine(y);
            for(int x=0;x<composite_.width();++x){
                const int k=x*4;
                int ba=baseLayerVisible_?base[k+3]:0;
                int fa=editLayerVisible_?layer[k+3]*editLayerOpacity_/100:0;
                int oa=fa+(ba*(255-fa)+127)/255;
                for(int c=0;c<3;++c){
                    int premul=layer[k+c]*fa+(base[k+c]*ba*(255-fa)+127)/255;
                    dst[k+c]=oa?uchar(std::clamp((premul+oa/2)/oa,0,255)):0;
                }
                dst[k+3]=uchar(oa);
            }
        }
    }
    for(const auto &layer:extraLayers_){
        if(!layer.visible||layer.opacity<=0)continue;
        for(int y=0;y<composite_.height();++y){auto *dst=composite_.scanLine(y);const auto *src=layer.image.constScanLine(y);
            for(int x=0;x<composite_.width();++x){int k=x*4;int fa=src[k+3]*layer.opacity/100;int ba=dst[k+3];int oa=fa+(ba*(255-fa)+127)/255;
                for(int ch=0;ch<3;++ch){int premul=src[k+ch]*fa+(dst[k+ch]*ba*(255-fa)+127)/255;dst[k+ch]=oa?uchar(std::clamp((premul+oa/2)/oa,0,255)):0;}dst[k+3]=uchar(oa);}}
    }
    fullTextureDirty_ = true;
    partialTextureDirty_ = {};
    setModified(revision_ != savedRevision_);
    update();
}
void SphereView::undo() {
    if (!linePoints_.isEmpty()) { linePoints_.removeLast(); update(); return; }
    if (meshCenter_) { resetMesh(); return; }
    if (undoStack_.empty() || editLayer_.isNull()) return;
    redoStack_.push_back({editLayer_, revision_});
    const auto prior = undoStack_.takeLast();
    editLayer_ = prior.layer;
    revision_ = prior.revision;
    refreshComposite();
}
void SphereView::redo() {
    resetMesh();
    if (redoStack_.empty() || editLayer_.isNull()) return;
    undoStack_.push_back({editLayer_, revision_});
    const auto later = redoStack_.takeLast();
    editLayer_ = later.layer;
    revision_ = later.revision;
    refreshComposite();
}
std::optional<SphericalAI::Patch> SphereView::prepareAiPatch() const {
    if (!hasAiSelection_) return std::nullopt;
    return SphericalAI::preparePatch(composite_, aiMask_);
}
void SphereView::clearAiSelection() {
    ++selectionRequest_;
    aiMask_ = {};
    aiMaskDirty_ = {};
    fullMaskDirty_ = true;
    hasAiSelection_ = false;
    update();
}
bool SphereView::applyAiResult(const SphericalAI::Patch &patch, const QImage &result) {
    if (!hasImage() || patch.image.isNull() || result.size() != patch.image.size())
        return false;
    pushUndo();
    const QRegion region = SphericalAI::applyPatch(editLayer_, composite_, patch,
        result.convertToFormat(QImage::Format_RGBA8888), toolStrength_);
    if (region.isEmpty()) {
        if (!undoStack_.isEmpty()) undoStack_.removeLast();
        return false;
    }
    partialTextureDirty_ += region;
    revision_ = nextRevision_++;
    setModified(revision_ != savedRevision_);
    clearAiSelection();
    update();
    return true;
}
void SphereView::smoothSeam() {
    if (!hasImage()) return;
    pushUndo();
    const int halfWidth = std::max(1, int(std::ceil(brushRadius_ * baseImage_.width() / 360.0)));
    const QRegion region = SphericalAI::smoothSeam(editLayer_, composite_, halfWidth);
    if (region.isEmpty()) {
        if (!undoStack_.isEmpty()) undoStack_.removeLast();
        emit statusMessage(tr("Шов уже совпадает — исправления не требуются."));
        return;
    }
    partialTextureDirty_ += region;
    revision_ = nextRevision_++;
    setModified(revision_ != savedRevision_);
    update();
    emit statusMessage(tr("Шов 0°/360° сглажен. Ctrl+Z — отменить."));
}
void SphereView::initializeGL() {
    initializeOpenGLFunctions();
    glClearColor(0.075f, 0.085f, 0.11f, 1.0f);
    glEnable(GL_DEPTH_TEST);
    shader_ = std::make_unique<QOpenGLShaderProgram>();
    const char *vs = R"(#version 330 core
layout(location=0) in vec3 inPosition;
layout(location=1) in vec2 inUV;
out vec2 vUV;
out vec3 vDirection;
uniform mat4 uMVP;
void main() { vUV = inUV; vDirection = inPosition; gl_Position = uMVP * vec4(inPosition, 1.0); }
)";
    const char *fs = R"(#version 330 core
in vec2 vUV;
in vec3 vDirection;
out vec4 fragColor;
uniform sampler2D uPanorama;
uniform sampler2D uMask;
uniform bool uShowMask;
uniform bool uColorPreview;
uniform bool uGrading, uGradingMasked;
uniform bool uGradient;
uniform bool uGradientLatitude;
uniform vec3 uGradientCenter;
uniform vec4 uGradientParams;
uniform bool uPanoramaCorrection;
uniform float uPanoramaCorrectionValues[28];
uniform float uGrade[17];
uniform bool uLevelPreview;
uniform bool uPoleStretchPreview;
uniform bool uProjectionPreview, uProjectionFill;
uniform int uProjectionType;
uniform vec4 uProjectionParams;
uniform float uPoleStretch;
uniform bool uPoleCylinder;
uniform bool uPoleOpening;
uniform float uPoleCylinderExtent;
uniform vec4 uLevelRotation;
uniform float uColorValues[6];
uniform bool uMesh;
uniform vec3 uMeshC, uMeshU, uMeshV;
uniform float uMeshExtent, uMeshStrength;
uniform vec2 uMeshOffsets[16];
vec3 meshDirection(vec3 d) {
    float z = dot(d,uMeshC);
    if (!uMesh || z <= 0.0) return d;
    vec2 p = vec2(dot(d,uMeshU),dot(d,uMeshV))/z/uMeshExtent;
    if (any(greaterThanEqual(abs(p),vec2(1.0)))) return d;
    vec2 g = (p+1.0)*1.5;
    ivec2 i = ivec2(floor(g)); vec2 f = fract(g);
    int k = i.y*4+i.x;
    vec2 off = mix(mix(uMeshOffsets[k],uMeshOffsets[k+1],f.x),mix(uMeshOffsets[k+4],uMeshOffsets[k+5],f.x),f.y);
    p += off*uMeshStrength;
    return normalize(uMeshC+uMeshExtent*(p.x*uMeshU+p.y*uMeshV));
}
uniform bool uShowCursor;
uniform vec3 uCursorDirection;
uniform float uCursorRadius;
uniform float uCursorPixelAngle;
const float PI = 3.14159265358979323846;
void main() {
    vec3 d = normalize(vDirection);
    vec3 sampleD = meshDirection(d);
    if(uLevelPreview){vec3 q=uLevelRotation.xyz;sampleD=normalize(sampleD+2.0*cross(q,cross(q,sampleD)+uLevelRotation.w*sampleD));}
    float u = 0.5 + atan(sampleD.x, -sampleD.z) / (2.0 * PI);
    // OpenGL treats the first row of QImage as the bottom texture row (v=0).
    float v = 0.5 - asin(clamp(sampleD.y, -1.0, 1.0)) / PI;
    if(uPoleStretchPreview){if(uPoleCylinder){float d=uPoleStretch>=0.0?v:1.0-v; if(d<uPoleCylinderExtent){float t=d/uPoleCylinderExtent;float q=t+(uPoleOpening?-0.98:2.0)*abs(uPoleStretch)*t*(1.0-t)*(1.0-t);v=uPoleStretch>=0.0?q*uPoleCylinderExtent:1.0-q*uPoleCylinderExtent;}}else v+=uPoleStretch;if(v<0.0 || v>1.0){fragColor=vec4(0.12,0.12,0.12,1);return;}}
    if(uProjectionPreview){
        float lat=(0.5-v)*180.0;
        float limit=lat>=0.0?uProjectionParams.x:uProjectionParams.y;
        if(abs(lat)>limit && !uProjectionFill){fragColor=vec4(0.12,0.12,0.12,1);return;}
        float a=min(abs(lat),limit);
        float t=uProjectionType==0?tan(a*PI/180.0)/tan(limit*PI/180.0):a/limit;
        if(uProjectionType==2)t=pow(t,uProjectionParams.w);
        v=lat>=0.0?uProjectionParams.z*(1.0-t):uProjectionParams.z+(1.0-uProjectionParams.z)*t;
    }
    fragColor = texture(uPanorama, vec2(u, v));
    if(uGradient){
        float angle=acos(clamp(dot(normalize(d),normalize(uGradientCenter)),-1.0,1.0))/PI;
        float coord=uGradientLatitude ? (1.0-d.y)*0.5 : angle;
        float mask=1.0-smoothstep(uGradientParams.x,uGradientParams.y,coord);
        vec3 rgb=fragColor.rgb;
        rgb+=vec3(uGradientParams.w*0.20,0.0,-uGradientParams.w*0.20);
        rgb+=(rgb-0.5)*uGradientParams.z*mask;
        fragColor.rgb=clamp(mix(fragColor.rgb,rgb,mask),0.0,1.0);
    }
    if(uPanoramaCorrection){
        vec3 rgb=fragColor.rgb;
        float sector=fract(u)*16.0;
        int si=int(floor(sector));
        float illum=mix(uPanoramaCorrectionValues[3+si],uPanoramaCorrectionValues[3+((si+1)%16)],fract(sector));
        vec3 corrected=rgb*vec3(uPanoramaCorrectionValues[0],uPanoramaCorrectionValues[1],uPanoramaCorrectionValues[2])*illum;
        float edge=max(0.0,1.0-min(u,1.0-u)/max(0.0001,uPanoramaCorrectionValues[19]));
        corrected+=vec3(uPanoramaCorrectionValues[20],uPanoramaCorrectionValues[21],uPanoramaCorrectionValues[22])*edge;
        fragColor.rgb=clamp(corrected,0.0,1.0);
    }
    if(uGrading){
        vec3 rgb=fragColor.rgb;
        vec3 z=pow(clamp((rgb-uGrade[0])/max(0.004,uGrade[1]-uGrade[0]),0.0,1.0),vec3(1.0/uGrade[2]));
        float l=dot(z,vec3(0.2126,0.7152,0.0722));
        z=(z-l)*(1.0+uGrade[5])+l;
        z=(z-0.5)*(1.0+uGrade[4])+0.5+uGrade[3]*0.25;
        z+=vec3(uGrade[7],uGrade[8],uGrade[9])*0.2+uGrade[6]*0.12*vec3(1,0,-1);
        z+=uGrade[10]*0.35*(1.0-l)*(1.0-l)+uGrade[11]*0.35*l*l;
        float centerLum=dot(rgb,vec3(0.2126,0.7152,0.0722));
        float localLum=0.25*(dot(texture(uPanorama,vec2(u+1.0/2048.0,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u-1.0/2048.0,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v+1.0/1024.0)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v-1.0/1024.0)).rgb,vec3(0.2126,0.7152,0.0722)));
        float fineDetail=centerLum-localLum;
        float dehaze=clamp(uGrade[14],-1.0,1.0);
        float dehazeLum=dot(z,vec3(0.2126,0.7152,0.0722));
        z+=(z-0.5)*dehaze*0.55-vec3(fineDetail*dehaze*0.35);
        z=mix(vec3(dehazeLum),z,clamp(1.0+dehaze*0.22,0.0,1.35));
        z+=vec3(fineDetail*uGrade[15]*2.2);
        z+=(rgb-vec3(centerLum))*uGrade[16]*0.32+vec3(fineDetail*uGrade[16]*1.4);
        float hdr=clamp(uGrade[12],0.0,1.0);
        float hdrLum=dot(z,vec3(0.2126,0.7152,0.0722));
        float compressed=hdrLum/(1.0+hdr*hdrLum*1.5);
        z=mix(z,z*(compressed/max(0.001,hdrLum))+vec3(hdr*0.06),hdr);
        vec2 px=vec2(1.0/2048.0,1.0/1024.0);
        float local=0.25*(dot(texture(uPanorama,vec2(u+px.x,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u-px.x,v)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v+px.y)).rgb,vec3(0.2126,0.7152,0.0722))
            +dot(texture(uPanorama,vec2(u,v-px.y)).rgb,vec3(0.2126,0.7152,0.0722)));
        z+=vec3((dot(rgb,vec3(0.2126,0.7152,0.0722))-local)*uGrade[13]*2.0);
        fragColor.rgb=mix(rgb,clamp(z,0.0,1.0),uGradingMasked?texture(uMask,vec2(u,v)).r:1.0);
    }
    if (uColorPreview) {
        vec3 rgb=fragColor.rgb;
        float lum=dot(rgb,vec3(0.2126,0.7152,0.0722));
        float tone=uColorValues[0]*0.25+uColorValues[4]*0.35*(1.0-lum)*(1.0-lum)+uColorValues[5]*0.35*lum*lum;
        vec3 z=(rgb-lum)*(1.0+uColorValues[2])+lum;
        z=(z-0.5)*(1.0+uColorValues[1])+0.5+tone;
        z+=uColorValues[3]*0.12*vec3(1,0,-1);
        fragColor.rgb=mix(rgb,clamp(z,0.0,1.0),texture(uMask,vec2(u,v)).r);
    }
    if (uShowMask) {
        float selected = texture(uMask, vec2(u, v)).r;
        fragColor.rgb = mix(fragColor.rgb, vec3(0.12, 0.65, 1.0), selected * 0.45);
    }
    if (uShowCursor) {
        // Same great-circle angular distance as the actual spherical brush.
        // The contour therefore wraps across 0/360 degrees and both poles.
        float angle = acos(clamp(dot(d, normalize(uCursorDirection)), -1.0, 1.0));
        float offset = abs(angle - uCursorRadius);
        float ringShadow = 1.0 - smoothstep(uCursorPixelAngle * 1.4,
                                             uCursorPixelAngle * 2.7, offset);
        float ring = 1.0 - smoothstep(uCursorPixelAngle * 0.45,
                                       uCursorPixelAngle * 1.4, offset);
        float inside = 1.0 - smoothstep(uCursorRadius - uCursorPixelAngle * 2.0,
                                         uCursorRadius, angle);
        fragColor.rgb = mix(fragColor.rgb, vec3(0.05, 0.32, 0.45), inside * 0.12);
        fragColor.rgb = mix(fragColor.rgb, vec3(0.02, 0.04, 0.08), ringShadow * 0.86);
        fragColor.rgb = mix(fragColor.rgb, vec3(0.15, 0.94, 1.0), ring * 0.94);
    }
}
)";
    if (!shader_->addShaderFromSourceCode(QOpenGLShader::Vertex, vs) ||
        !shader_->addShaderFromSourceCode(QOpenGLShader::Fragment, fs) ||
        !shader_->link()) {
        qFatal("Cannot initialize panorama OpenGL shader");
    }
    std::vector<float> vertices;
    std::vector<unsigned int> indices;
    constexpr int slices = 256, stacks = 128;
    for (int y = 0; y <= stacks; ++y) {
        const float v = float(y) / stacks;
        const float latitude = (0.5f - v) * PI;
        for (int x = 0; x <= slices; ++x) {
            const float u = float(x) / slices;
            const QVector3D d = sphereDir((u * 2.0f - 1.0f) * PI, latitude);
            // QImage rows are top-first; GL sees row 0 at texture coordinate v=0.
            vertices.insert(vertices.end(), {d.x(), d.y(), d.z(), u, v});
        }
    }
    for (int y = 0; y < stacks; ++y) for (int x = 0; x < slices; ++x) {
        const unsigned a = y * (slices + 1) + x;
        const unsigned b = a + slices + 1;
        indices.insert(indices.end(), {a, b, a + 1, a + 1, b, b + 1});
    }
    indexCount_ = GLsizei(indices.size());
    vertexArray_.create();
    vertexArray_.bind();
    vertexBuffer_.create();
    vertexBuffer_.bind();
    vertexBuffer_.allocate(vertices.data(), int(vertices.size() * sizeof(float)));
    indexBuffer_.create();
    indexBuffer_.bind();
    indexBuffer_.allocate(indices.data(), int(indices.size() * sizeof(unsigned int)));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          reinterpret_cast<const void*>(3 * sizeof(float)));
    vertexArray_.release();
    vertexBuffer_.release();
    indexBuffer_.release();
    glGenTextures(1, &texture_);
    glGenTextures(1, &maskTexture_);
    fullTextureDirty_ = true;
    fullMaskDirty_ = true;
}
void SphereView::resizeGL(int, int) {}
void SphereView::uploadTexture() {
    if ((!fullTextureDirty_ && partialTextureDirty_.isEmpty()) || !texture_ || composite_.isNull()) return;
    glBindTexture(GL_TEXTURE_2D, texture_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (fullTextureDirty_) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, composite_.width(), composite_.height(),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, composite_.constBits());
    } else {
        // Upload edited rows/rectangles only, instead of the entire 8K/16K image.
        glPixelStorei(GL_UNPACK_ROW_LENGTH, composite_.width());
        for (const QRect &rect : partialTextureDirty_) {
            glPixelStorei(GL_UNPACK_SKIP_ROWS, rect.y());
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, rect.x());
            glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x(), rect.y(), rect.width(), rect.height(),
                            GL_RGBA, GL_UNSIGNED_BYTE, composite_.constBits());
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    fullTextureDirty_ = false;
    partialTextureDirty_ = {};
}
void SphereView::uploadMaskTexture() {
    if (aiMask_.isNull() || !maskTexture_ ||
        (!fullMaskDirty_ && aiMaskDirty_.isEmpty())) return;
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, maskTexture_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, aiMask_.bytesPerLine());
    if (fullMaskDirty_) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, aiMask_.width(), aiMask_.height(),
                     0, GL_RED, GL_UNSIGNED_BYTE, aiMask_.constBits());
    } else {
        for (const QRect &rect : aiMaskDirty_) {
            glPixelStorei(GL_UNPACK_SKIP_ROWS, rect.y());
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, rect.x());
            glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x(), rect.y(), rect.width(), rect.height(),
                            GL_RED, GL_UNSIGNED_BYTE, aiMask_.constBits());
        }
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    fullMaskDirty_ = false;
    aiMaskDirty_ = {};
    glActiveTexture(GL_TEXTURE0);
}
void SphereView::paintGL() {
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (!shader_ || composite_.isNull()) return;
    uploadTexture();
    uploadMaskTexture();
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
    QMatrix4x4 projection;
    projection.perspective(fov_, float(width()) / std::max(1, height()), 0.01f, 10.0f);
    QMatrix4x4 view;
    view.rotate(-pitch_, 1, 0, 0);
    view.rotate(-yaw_, 0, 1, 0);
    shader_->bind();
    shader_->setUniformValue("uMVP", projection * view);
    shader_->setUniformValue("uPanorama", 0);
    shader_->setUniformValue("uMesh", mode_ == Mode::MeshWarp && meshCenter_.has_value());
    if (meshCenter_) {
        shader_->setUniformValue("uMeshC", *meshCenter_);
        shader_->setUniformValue("uMeshU", meshU_);
        shader_->setUniformValue("uMeshV", meshV_);
        shader_->setUniformValue("uMeshExtent", meshExtent_);
        shader_->setUniformValue("uMeshStrength", float(toolStrength_));
        shader_->setUniformValueArray("uMeshOffsets", meshOffsets_.constData(), 16);
    }
    shader_->setUniformValue("uMask", 1);
    shader_->setUniformValue("uColorPreview",colorPreview_);
    shader_->setUniformValue("uGrading",gradingPreview_);
    shader_->setUniformValue("uPanoramaCorrection",panoramaCorrectionPreview_);
    shader_->setUniformValue("uGradient",gradientPreview_);
    shader_->setUniformValue("uGradientLatitude",gradientLatitude_);
    shader_->setUniformValue("uGradientCenter",gradientCenter_);
    shader_->setUniformValue("uGradientParams",QVector4D(gradientInner_,gradientOuter_,gradientStrength_,gradientWarmth_));
    shader_->setUniformValueArray("uPanoramaCorrectionValues",panoramaCorrection_,28,1);
    shader_->setUniformValue("uGradingMasked",gradingMasked_);
    shader_->setUniformValueArray("uGrade",grading_,17,1);
    shader_->setUniformValue("uLevelPreview",levelPreview_);
    shader_->setUniformValue("uProjectionPreview",projectionPreview_);
    shader_->setUniformValue("uProjectionFill",projectionFill_);
    shader_->setUniformValue("uProjectionType",projectionType_);
    shader_->setUniformValue("uProjectionParams",QVector4D(projectionTop_,projectionBottom_,projectionHorizon_,projectionCurve_));
    shader_->setUniformValue("uPoleStretchPreview",poleStretchPreview_);
    shader_->setUniformValue("uPoleStretch",poleStretch_);
    shader_->setUniformValue("uPoleCylinder",poleCylinder_);
    shader_->setUniformValue("uPoleOpening",poleOpening_);
    shader_->setUniformValue("uPoleCylinderExtent",poleCylinderExtent_);
    shader_->setUniformValue("uLevelRotation",QVector4D(levelRotation_.x(),levelRotation_.y(),levelRotation_.z(),levelRotation_.scalar()));
    shader_->setUniformValueArray("uColorValues",colorValues_,6,1);
    shader_->setUniformValue("uShowMask", hasAiSelection_ && !aiMask_.isNull());
    shader_->setUniformValue("uShowCursor", cursorInside_ && mode_ != Mode::Navigate &&
                                           !dragging_ && !composite_.isNull());
    shader_->setUniformValue("uCursorDirection", cursorDirection_);
    shader_->setUniformValue("uCursorRadius", float(brushRadius_) * rad);
    shader_->setUniformValue("uCursorPixelAngle", std::max(0.0002f,
        fov_ * rad / float(std::max(1, height()))));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, maskTexture_);
    glActiveTexture(GL_TEXTURE0);
    vertexArray_.bind();
    glDrawElements(GL_TRIANGLES, indexCount_, GL_UNSIGNED_INT, nullptr);
    vertexArray_.release();
    shader_->release();
    if(levelPreview_){QPainter p(this);p.setPen(QPen(Qt::yellow,1,Qt::DashLine));p.drawLine(0,height()/2,width(),height()/2);}
    if(sphericalWarpDragging_){
        QPainter p(this);p.setRenderHint(QPainter::Antialiasing);
        auto projectPoint=[&](const QVector3D &d)->std::optional<QPointF>{
            const QVector4D q=projection*view*QVector4D(d,1);
            if(q.w()<=0.001f)return {};
            return QPointF((q.x()/q.w()+1.0f)*width()/2.0f,(1.0f-q.y()/q.w())*height()/2.0f);
        };
        const auto a=projectPoint(sphericalWarpStart_),b=projectPoint(sphericalWarpEnd_);
        p.setPen(QPen(QColor(40,210,255),2,Qt::DashLine));
        if(a&&b){p.drawLine(*a,*b);p.setBrush(QColor(40,210,255,55));p.drawEllipse(*a,6,6);p.setBrush(QColor(40,210,255,150));p.drawEllipse(*b,5,5);}
        if(b){p.setPen(QPen(QColor(40,210,255),1));p.setBrush(Qt::NoBrush);p.drawEllipse(*b,brushRadius_*height()/std::max(1.0f,fov_),brushRadius_*height()/std::max(1.0f,fov_));}
    }

    if (diagnosticDocument_==documentId_ && diagnosticRevision_==revision_ && !diagnosticMarks_.isEmpty()) {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        for(const auto &m:diagnosticMarks_){
            auto p=projection*view*QVector4D(m.direction,1);
            if(p.w()<=0.001f)continue;
            QPointF pos((p.x()/p.w()+1)*width()/2,(1-p.y()/p.w())*height()/2);
            if(!rect().adjusted(-20,-20,20,20).contains(pos.toPoint()))continue;
            painter.setPen(QPen(m.color,2));
            QColor fill=m.color;fill.setAlpha(65);painter.setBrush(fill);
            painter.drawEllipse(pos,13,13);
            painter.drawText(pos+QPointF(17,-8),m.label);
        }
    }
    if (mode_ == Mode::MeshWarp && meshCenter_) {
        QPainter painter(this); painter.setPen(QPen(Qt::cyan, 1));
        QPointF pts[16]; bool visible[16];
        for(int i=0;i<16;++i) {
            QVector2D p(-1.f+2.f*(i%4)/3.f,-1.f+2.f*(i/4)/3.f);
            p -= meshOffsets_[i]*float(toolStrength_);
            QVector4D q=projection*view*QVector4D((*meshCenter_+meshExtent_*(p.x()*meshU_+p.y()*meshV_)).normalized(),1);
            visible[i]=q.w()>0; if(visible[i]) pts[i]=QPointF((q.x()/q.w()+1)*width()/2,(1-q.y()/q.w())*height()/2);
        }
        for(int i=0;i<16;++i) if(visible[i]) {
            if(i%4<3 && visible[i+1]) painter.drawLine(pts[i],pts[i+1]);
            if(i/4<3 && visible[i+4]) painter.drawLine(pts[i],pts[i+4]);
            const bool fixedCorner=i==0||i==3||i==12||i==15;
            painter.setPen(QPen(fixedCorner?QColor(130,150,160):QColor(40,220,255),1));
            painter.setBrush(i==meshDrag_?QColor(255,190,40):fixedCorner?QColor(70,80,90):QColor(20,150,190));
            painter.drawEllipse(pts[i],fixedCorner?3:6,fixedCorner?3:6);
        }
    }
    if (mode_ == Mode::Straighten && !linePoints_.isEmpty()) {
        QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
        auto project=[&](const QVector3D &d)->std::optional<QPointF>{
            auto p=projection*view*QVector4D(d,1);
            if(p.w()<=0.001f) return {};
            return QPointF((p.x()/p.w()+1)*width()/2,(1-p.y()/p.w())*height()/2);
        };
        painter.setPen(QPen(Qt::yellow,2));
        std::optional<QPointF> prev;
        for(const auto &d:linePoints_) {
            auto p=project(d); if(p){painter.drawEllipse(*p,4,4);if(prev)painter.drawLine(*prev,*p);} prev=p;
        }
        auto a=project(linePoints_.front()), b=project(linePoints_.back());
        painter.setPen(QPen(Qt::cyan,2,Qt::DashLine)); if(a&&b)painter.drawLine(*a,*b);
    }
    if(mode_==Mode::ObjectSelect && !objectSelection_.isNull()){
        QPainter painter(this);painter.setPen(QPen(QColor(255,210,40,210),1));
        const int step=std::max(1,objectSelection_.width()/700);
        for(int y=0;y<objectSelection_.height();y+=step){const uchar *row=objectSelection_.constScanLine(y);
            for(int x=0;x<objectSelection_.width();x+=step)if(row[x]){
                const float lon=(float(x)/objectSelection_.width()-0.5f)*2.f*float(3.14159265358979323846);
                const float lat=(0.5f-float(y)/objectSelection_.height())*float(3.14159265358979323846);
                QVector3D d(std::cos(lat)*std::sin(lon),std::sin(lat),-std::cos(lat)*std::cos(lon));
                QMatrix4x4 pr;pr.perspective(fov_,float(width())/std::max(1,height()),0.01f,10.f);QMatrix4x4 vw;vw.rotate(-pitch_,1,0,0);vw.rotate(-yaw_,0,1,0);
                const QVector4D p=pr*vw*QVector4D(d,1);if(p.w()>0)painter.drawPoint(QPointF((p.x()/p.w()+1)*width()/2,(1-p.y()/p.w())*height()/2));
            }
        }
    }
    if (mode_ == Mode::RoundObject && roundCenter_) {
        QPainter painter(this);
        painter.setPen(QPen(Qt::cyan, 2));
        const auto mark = [&](const QVector3D &d) {
            const QVector4D p = projection * view * QVector4D(d, 1);
            if (p.w() > 0) painter.drawEllipse(QPointF((p.x()/p.w()+1)*width()/2, (1-p.y()/p.w())*height()/2), 4, 4);
        };
        mark(*roundCenter_); for (const auto &d : roundContour_) mark(d);
    }
}
QVector3D SphereView::directionFromScreen(const QPointF &pos) const {
    // Use the same projection and camera matrices for painting and rendering.
    QMatrix4x4 projection;
    projection.perspective(fov_, float(width()) / std::max(1, height()), 0.01f, 10.0f);
    QMatrix4x4 view;
    view.rotate(-pitch_, 1, 0, 0);
    view.rotate(-yaw_, 0, 1, 0);
    bool invertible = false;
    const QMatrix4x4 inverse = (projection * view).inverted(&invertible);
    if (!invertible) return QVector3D(0, 0, -1);
    const float nx = 2.0f * float(pos.x()) / std::max(1, width()) - 1.0f;
    const float ny = 1.0f - 2.0f * float(pos.y()) / std::max(1, height());
    const QVector4D nearPoint = inverse * QVector4D(nx, ny, -1.0f, 1.0f);
    const QVector4D farPoint = inverse * QVector4D(nx, ny, 1.0f, 1.0f);
    return (farPoint.toVector3DAffine() - nearPoint.toVector3DAffine()).normalized();
}
void SphereView::paintAt(const QVector3D &direction) {
    if (editLayer_.isNull()) return;
    if (mode_ == Mode::AiSharpen || mode_ == Mode::AiInpaint) {
        if (aiMask_.isNull()) {
            aiMask_ = QImage(baseImage_.size(), QImage::Format_Grayscale8);
            aiMask_.fill(0);
            fullMaskDirty_ = true;
        }
        const QRegion region = SphericalAI::paintMask(aiMask_, direction, brushRadius_);
        if (!region.isEmpty()) {
            aiMaskDirty_ += region;
            hasAiSelection_ = true;
            update();
        }
        return;
    }
    if (mode_ == Mode::Smudge || mode_ == Mode::Push ||
        mode_ == Mode::Bloat || mode_ == Mode::Pinch ||
        mode_ == Mode::SphericalStretch || mode_ == Mode::SphericalCompress) {
        SphericalLiquify::Tool tool = SphericalLiquify::Tool::Smudge;
        if (mode_ == Mode::Push) tool = SphericalLiquify::Tool::Push;
        if (mode_ == Mode::Bloat) tool = SphericalLiquify::Tool::Bloat;
        if (mode_ == Mode::Pinch) tool = SphericalLiquify::Tool::Pinch;
        if (mode_ == Mode::SphericalStretch) tool = SphericalLiquify::Tool::Stretch;
        if (mode_ == Mode::SphericalCompress) tool = SphericalLiquify::Tool::Compress;
        const QVector3D previous = lastStroke_.value_or(direction);
        const QRegion region = SphericalLiquify::apply(editLayer_, composite_,
            composite_, direction, previous, brushRadius_, toolStrength_, tool);
        if (region.isEmpty()) return;
        partialTextureDirty_ += region;
        if (!strokeHasChanged_) {
            strokeHasChanged_ = true;
            revision_ = nextRevision_++;
        }
        setModified(revision_ != savedRevision_);
        update();
        return;
    }
    SphericalRaster::Tool tool = SphericalRaster::Tool::Brush;
    if (mode_ == Mode::Eraser) tool = SphericalRaster::Tool::Eraser;
    if (mode_ == Mode::CloneStamp) tool = SphericalRaster::Tool::CloneStamp;
    const QImage *sampleImage = tool == SphericalRaster::Tool::CloneStamp ? &cloneSnapshot_ : nullptr;
    const QRegion region = SphericalRaster::applyDab(editLayer_, composite_, baseImage_, sampleImage,
        direction, brushRadius_, tool, brushColor_, cloneRotation_);
    if (region.isEmpty()) return;
    partialTextureDirty_ += region;
    if (!strokeHasChanged_) {
        strokeHasChanged_ = true;
        revision_ = nextRevision_++;
    }
    setModified(revision_ != savedRevision_);
    update();
}
void SphereView::strokeBetween(const QVector3D &a, const QVector3D &b) {
    const float angle = std::acos(clampf(QVector3D::dotProduct(a, b), -1, 1));
    const float spacing = std::max(0.001f, float(brushRadius_) * rad * 0.4f);
    const int steps = std::clamp(int(std::ceil(angle / spacing)), 1, 4096);
    for (int i = 1; i <= steps; ++i) {
        const float t = float(i) / steps;
        // Normalized interpolation is accurate for short mouse-move segments.
        if (mode_ == Mode::Smudge || mode_ == Mode::Push ||
            mode_ == Mode::SphericalStretch || mode_ == Mode::SphericalCompress) {
            const float prevT = float(i - 1) / steps;
            lastStroke_ = ((1 - prevT) * a + prevT * b).normalized();
        }
        paintAt(((1 - t) * a + t * b).normalized());
    }
}
void SphereView::mousePressEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton && event->button() != Qt::RightButton) return;
    cursorInside_ = true;
    cursorDirection_ = directionFromScreen(event->position());
    lastMouse_ = event->pos();
    if(architecturePicking_ && event->button()==Qt::LeftButton && hasImage()){
        architectureGuidePoints_.append(cursorDirection_);
        if(architectureGuidePoints_.size()>=2){
            architecturePicking_=false;
            emit architectureGuidePointPicked();
        }else emit statusMessage(tr("Первая точка вертикали выбрана. Укажите вторую точку на той же линии."));
        update();
        event->accept();
        return;
    }
    if(gradientPicking_ && event->button()==Qt::LeftButton && hasImage()){
        gradientCenter_=cursorDirection_;
        gradientPicking_=false;
        emit gradientCenterPicked();
        update();
        event->accept();
        return;
    }
    if(levelPreview_ && event->button()==Qt::LeftButton){
        levelDragging_=true;levelAnchor_=cursorDirection_;event->accept();return;
    }
    if(mode_==Mode::ObjectSelect && event->button()==Qt::LeftButton && hasImage()){
        if(selectedExtraLayer_>=0){objectDragging_=true;objectLastUv_=sphereUv(cursorDirection_);}
        else {objectSelecting_=true;if(objectSelection_.size()!=composite_.size()){objectSelection_=QImage(composite_.size(),QImage::Format_Grayscale8);objectSelection_.fill(0);}
            const auto uv=sphereUv(cursorDirection_);const int cx=int(uv.x()*objectSelection_.width()),cy=int(uv.y()*objectSelection_.height());
            const int radius=std::max(2,int(brushRadius_*objectSelection_.height()/180.0));
            for(int y=std::max(0,cy-radius);y<std::min(objectSelection_.height(),cy+radius+1);++y){auto *row=objectSelection_.scanLine(y);for(int x=0;x<objectSelection_.width();++x){int dx=std::abs(x-cx);dx=std::min(dx,objectSelection_.width()-dx);if(dx*dx+(y-cy)*(y-cy)<=radius*radius)row[x]=255;}}
        }
        event->accept();update();return;
    }
    if(mode_==Mode::SmartSelect && event->button()==Qt::LeftButton && hasImage()){
        smartSelect(cursorDirection_,event->modifiers() & Qt::AltModifier ? -1 : event->modifiers() & Qt::ShiftModifier ? 1 : 0);
        event->accept();return;
    }
    if (mode_ == Mode::SphericalWarp && event->button()==Qt::LeftButton && hasImage()) {
        sphericalWarpStart_=cursorDirection_;
        sphericalWarpEnd_=cursorDirection_;
        sphericalWarpDragging_=true;
        event->accept();update();return;
    }
    if (mode_ == Mode::Straighten && event->button()==Qt::LeftButton && hasImage()) {
        if (linePoints_.size()<128) linePoints_.append(cursorDirection_);
        update(); event->accept(); return;
    }
    if (mode_ == Mode::MeshWarp && event->button()==Qt::LeftButton && hasImage()) {
        if (!meshCenter_) {
            meshCenter_=cursorDirection_;
            meshU_=QVector3D::crossProduct(std::abs(cursorDirection_.y())<0.9f?QVector3D(0,1,0):QVector3D(1,0,0),cursorDirection_).normalized();
            meshV_=QVector3D::crossProduct(cursorDirection_,meshU_).normalized();
            meshExtent_=std::tan(float(brushRadius_)*rad);
            meshOffsets_.fill(QVector2D(),16);
        } else {
            // Pick the closest visible control point in screen space. All
            // non-corner nodes are editable; fixed corners keep the patch stable.
            QMatrix4x4 projection;
            projection.perspective(fov_, float(width())/std::max(1,height()), 0.01f, 10.0f);
            QMatrix4x4 view;
            view.rotate(-pitch_,1,0,0); view.rotate(-yaw_,0,1,0);
            float bestDistance=20.0f;
            for(int i=0;i<16;++i) {
                if(i==0||i==3||i==12||i==15) continue;
                QVector2D node(-1.f+2.f*(i%4)/3.f,-1.f+2.f*(i/4)/3.f);
                node-=meshOffsets_[i]*float(toolStrength_);
                const QVector3D dir=(*meshCenter_+meshExtent_*(node.x()*meshU_+node.y()*meshV_)).normalized();
                const QVector4D q=projection*view*QVector4D(dir,1);
                if(q.w()<=0.001f)continue;
                const QPointF screen((q.x()/q.w()+1)*width()/2.0,(1-q.y()/q.w())*height()/2.0);
                const float distance=float(QLineF(screen,event->position()).length());
                if(distance<bestDistance){bestDistance=distance;meshDrag_=i;}
            }
            meshDragging_=meshDrag_>=0;
        }
        update(); event->accept(); return;
    }
    if (mode_ == Mode::RoundObject && event->button() == Qt::LeftButton && hasImage()) {
        if (!roundCenter_) roundCenter_ = cursorDirection_;
        else roundContour_.append(cursorDirection_);
        update(); event->accept(); return;
    }
    if (event->button() == Qt::LeftButton && mode_ == Mode::CloneStamp &&
        (event->modifiers() & Qt::ControlModifier) && hasImage()) {
        cloneSource_ = directionFromScreen(event->position());
        emit statusMessage(tr("Источник штампа выбран. Проведите левой кнопкой, чтобы скопировать на сферу."));
    } else if (mode_ != Mode::Navigate && event->button() == Qt::LeftButton && hasImage()) {
        if (mode_ == Mode::CloneStamp && !cloneSource_) {
            emit statusMessage(tr("Сначала выберите источник: Ctrl + щелчок левой кнопкой."));
            event->accept();
            return;
        }
        strokeHasChanged_ = false;
        if (mode_ != Mode::AiSharpen && mode_ != Mode::AiInpaint)
            pushUndo();
        painting_ = true;
        lastStroke_ = directionFromScreen(event->position());
        if (mode_ == Mode::CloneStamp) {
            cloneSnapshot_ = composite_;
            cloneRotation_ = QQuaternion::rotationTo(*lastStroke_, *cloneSource_);
        }
        if (mode_ != Mode::Smudge && mode_ != Mode::Push &&
            mode_ != Mode::SphericalStretch && mode_ != Mode::SphericalCompress)
            paintAt(*lastStroke_);
    } else dragging_ = true;
    event->accept();
}
void SphereView::mouseMoveEvent(QMouseEvent *event) {
    cursorInside_ = rect().contains(event->pos());
    if(levelPreview_ && levelDragging_ && (event->buttons() & Qt::LeftButton)){
        const auto next=directionFromScreen(event->position());
        QQuaternion delta;
        if(event->modifiers() & Qt::ShiftModifier){
            const QPointF center(width()/2.0,height()/2.0);
            const QPointF a=QPointF(lastMouse_)-center,b=event->position()-center;
            if(a.manhattanLength()>5 && b.manhattanLength()>5){
                float angle=float((std::atan2(b.y(),b.x())-std::atan2(a.y(),a.x()))/rad);
                delta=QQuaternion::fromAxisAndAngle(directionFromScreen(center),-angle);
            }
        }else delta=QQuaternion::rotationTo(next,levelAnchor_);
        levelRotation_=(levelRotation_*delta).normalized();levelAnchor_=next;lastMouse_=event->pos();
        levelRotationChanged();update();event->accept();return;
    }
    if(mode_==Mode::ObjectSelect && objectDragging_ && selectedExtraLayer_>=0 && (event->buttons()&Qt::LeftButton)){
        const QPointF uv=sphereUv(directionFromScreen(event->position()));
        int dx=int((uv.x()-objectLastUv_.x())*baseImage_.width());
        if(dx>baseImage_.width()/2)dx-=baseImage_.width();if(dx< -baseImage_.width()/2)dx+=baseImage_.width();
        int dy=int((uv.y()-objectLastUv_.y())*baseImage_.height());
        moveSelectedLayer(dx,dy);objectLastUv_=uv;event->accept();return;
    }
    if(mode_==Mode::ObjectSelect && objectSelecting_ && (event->buttons()&Qt::LeftButton)){
        const auto uv=sphereUv(directionFromScreen(event->position()));const int cx=int(uv.x()*objectSelection_.width()),cy=int(uv.y()*objectSelection_.height());
        const int radius=std::max(2,int(brushRadius_*objectSelection_.height()/180.0));
        for(int y=std::max(0,cy-radius);y<std::min(objectSelection_.height(),cy+radius+1);++y){auto *row=objectSelection_.scanLine(y);for(int x=0;x<objectSelection_.width();++x){int dx=std::abs(x-cx);dx=std::min(dx,objectSelection_.width()-dx);if(dx*dx+(y-cy)*(y-cy)<=radius*radius)row[x]=255;}}
        update();event->accept();return;
    }
    if(mode_==Mode::SphericalWarp && sphericalWarpDragging_ && (event->buttons() & Qt::LeftButton)){
        sphericalWarpEnd_=directionFromScreen(event->position());
        cursorDirection_=sphericalWarpEnd_;
        lastMouse_=event->pos();
        update();event->accept();return;
    }
    if (mode_==Mode::MeshWarp && meshCenter_ && meshDragging_ && meshDrag_>=0 && (event->buttons() & Qt::LeftButton)) {
        auto d=directionFromScreen(event->position()); float z=QVector3D::dotProduct(d,*meshCenter_);
        if(z>0) {
            QVector2D p(QVector3D::dotProduct(d,meshU_)/z/meshExtent_,QVector3D::dotProduct(d,meshV_)/z/meshExtent_);
            QVector2D node(-1.f+2.f*(meshDrag_%4)/3.f,-1.f+2.f*(meshDrag_/4)/3.f);
            auto off=(node-p)/float(std::max(0.01,toolStrength_));
            meshOffsets_[meshDrag_]=QVector2D(clampf(off.x(),-0.65f,0.65f),clampf(off.y(),-0.65f,0.65f));
        }
    } else if (painting_ && (event->buttons() & Qt::LeftButton)) {
        const auto next = directionFromScreen(event->position());
        if (lastStroke_) strokeBetween(*lastStroke_, next);
        else paintAt(next);
        lastStroke_ = next;
    } else if (dragging_ && (event->buttons() & (Qt::LeftButton | Qt::RightButton))) {
        const QPoint delta = event->pos() - lastMouse_;
        yaw_ += delta.x() * 0.22f;
        if (!poleView_) pitch_ = clampf(pitch_ + delta.y() * 0.22f, -89.9f, 89.9f);
        update();
    }
    // Compute after navigation, so the ring remains centered beneath the pointer.
    cursorDirection_ = directionFromScreen(event->position());
    lastMouse_ = event->pos();
    update(); // Redraw the cursor even when no mouse button is pressed.
    event->accept();
}
void SphereView::mouseReleaseEvent(QMouseEvent *event) {
    if(event->button()==Qt::LeftButton&&(objectSelecting_||objectDragging_)){objectSelecting_=objectDragging_=false;event->accept();update();return;}
    if(event->button()==Qt::LeftButton)levelDragging_=false;
    if(event->button()==Qt::LeftButton && sphericalWarpDragging_){
        sphericalWarpEnd_=directionFromScreen(event->position());
        sphericalWarpDragging_=false;
        if((sphericalWarpStart_-sphericalWarpEnd_).lengthSquared()>1e-8f){
            pushUndo();
            const QRegion changed=SphericalLiquify::applyDrag(editLayer_,composite_,composite_,
                sphericalWarpStart_,sphericalWarpEnd_,brushRadius_,toolStrength_);
            if(!changed.isEmpty()){
                partialTextureDirty_+=changed;
                revision_=nextRevision_++;
                setModified(revision_!=savedRevision_);
                emit statusMessage(tr("Участок сферы перемещён. Ctrl+Z — отменить."));
            }else if(!undoStack_.isEmpty())undoStack_.removeLast();
        }
        update();event->accept();return;
    }
    if (event->button() == Qt::LeftButton) {
        meshDrag_ = -1;
        meshDragging_ = false;
        painting_ = false;
        lastStroke_.reset();
        cloneSnapshot_ = {};
    }
    dragging_ = false;
    update();
    event->accept();
}
void SphereView::wheelEvent(QWheelEvent *event) {
    fov_ = clampf(fov_ - event->angleDelta().y() / 120.0f * 4.0f, 20.0f, 110.0f);
    cursorDirection_ = directionFromScreen(event->position());
    update();
    event->accept();
}
void SphereView::enterEvent(QEnterEvent *event) {
    cursorInside_ = true;
    cursorDirection_ = directionFromScreen(event->position());
    update();
    QOpenGLWidget::enterEvent(event);
}
void SphereView::leaveEvent(QEvent *event) {
    cursorInside_ = false;
    update();
    QOpenGLWidget::leaveEvent(event);
}

void SphereView::roundObject() {
    if (mode_ != Mode::RoundObject || !roundCenter_ || roundContour_.size() < 4 || !hasImage()) {
        emit statusMessage(tr("Укажите центр и минимум четыре точки по контуру объекта.")); return;
    }
    const QVector3D c = *roundCenter_;
    const QVector3D axis = std::abs(c.y()) < 0.9f ? QVector3D(0,1,0) : QVector3D(1,0,0);
    const QVector3D u = QVector3D::crossProduct(axis,c).normalized();
    const QVector3D v = QVector3D::crossProduct(c,u).normalized();
    std::vector<std::pair<double,double>> samples;
    double target = 0, outer = 0;
    for (const auto &d : roundContour_) {
        double a = std::atan2(QVector3D::dotProduct(d,v), QVector3D::dotProduct(d,u));
        double r = std::acos(clampf(QVector3D::dotProduct(c,d),-1,1));
        if (r < 0.001 || r > PI/3) continue;
        samples.emplace_back(a,r); target += r; outer = std::max(outer,r);
    }
    if (samples.size() < 4) return;
    std::sort(samples.begin(),samples.end());
    target /= samples.size();
    for (size_t i=0;i<samples.size();++i) {
        double gap = (i+1<samples.size()?samples[i+1].first:samples.front().first+2*PI)-samples[i].first;
        if (gap > PI/2+0.01) { emit statusMessage(tr("Добавьте точки по всему контуру без больших промежутков.")); return; }
    }
    outer = std::min(double(PI)*0.49, outer*1.35);
    samples.insert(samples.begin(), {samples.back().first-2*PI,samples.back().second});
    samples.push_back({samples[1].first+2*PI,samples[1].second});
    const QImage source = composite_;
    pushUndo();
    const int w=source.width(), h=source.height();
    QRegion dirty;
    for (int y=0;y<h;++y) {
        double lat=PI*(0.5-(y+0.5)/h);
        if (std::abs(lat-std::asin(clampf(c.y(),-1,1)))>outer) continue;
        int start=-1;
        for (int x=0;x<w;++x) {
            const auto d=SphericalRaster::pixelDirection(x,y,w,h);
            double r=std::acos(clampf(QVector3D::dotProduct(c,d),-1,1));
            if (r>=outer || r<1e-7) {
                if(start>=0){dirty+=QRect(start,y,x-start,1);start=-1;} continue;
            }
            double a=std::atan2(QVector3D::dotProduct(d,v),QVector3D::dotProduct(d,u));
            auto hi=std::upper_bound(samples.begin(),samples.end(),a,[](double x,const auto &p){return x<p.first;});
            if(hi==samples.begin()||hi==samples.end()) continue;
            auto lo=hi-1;
            double t=(a-lo->first)/std::max(1e-9,hi->first-lo->first);
            double old=lo->second+(hi->second-lo->second)*t;
            double desired=old+(target-old)*toolStrength_;
            double sr=r<=desired?r*old/desired:old+(r-desired)*(outer-old)/(outer-desired);
            const auto tangent=(d-c*float(std::cos(r))).normalized();
            auto p=SphericalRaster::sampleDirection(source,c*float(std::cos(sr))+tangent*float(std::sin(sr)));
            QColor color=QColor::fromRgb(p);
            editLayer_.setPixelColor(x,y,color); composite_.setPixelColor(x,y,color);
            if(start<0)start=x;
        }
        if(start>=0)dirty+=QRect(start,y,w-start,1);
    }
    partialTextureDirty_+=dirty; revision_=nextRevision_++; setModified(revision_!=savedRevision_);
    roundCenter_.reset();roundContour_.clear();update();
    emit statusMessage(tr("Округление применено. Ctrl+Z — отменить."));
}

void SphereView::resetMesh() {
    meshCenter_.reset(); meshOffsets_.clear(); meshDrag_=-1; update();
}
void SphereView::applyMesh() {
    if (!meshCenter_ || meshOffsets_.size()!=16 || mode_!=Mode::MeshWarp) return;
    bool changed=false; for(const auto &o:meshOffsets_) if(!o.isNull()) changed=true;
    if(!changed){resetMesh();return;}
    const QImage source=composite_;
    pushUndo();
    QRegion dirty;
    for(int y=0;y<source.height();++y) {
        int start=-1;
        for(int x=0;x<source.width();++x) {
            auto d=SphericalRaster::pixelDirection(x,y,source.width(),source.height());
            float z=QVector3D::dotProduct(d,*meshCenter_);
            float px=QVector3D::dotProduct(d,meshU_)/std::max(z,1e-8f)/meshExtent_;
            float py=QVector3D::dotProduct(d,meshV_)/std::max(z,1e-8f)/meshExtent_;
            if(z<=0 || std::abs(px)>=1 || std::abs(py)>=1) {
                if(start>=0){dirty+=QRect(start,y,x-start,1);start=-1;} continue;
            }
            float gx=(px+1)*1.5f,gy=(py+1)*1.5f;
            int ix=std::min(2,int(gx)),iy=std::min(2,int(gy)),k=iy*4+ix;
            float fx=gx-ix,fy=gy-iy;
            auto off=((meshOffsets_[k]*(1-fx)+meshOffsets_[k+1]*fx)*(1-fy)+(meshOffsets_[k+4]*(1-fx)+meshOffsets_[k+5]*fx)*fy)*float(toolStrength_);
            auto sample=(*meshCenter_+meshExtent_*((px+off.x())*meshU_+(py+off.y())*meshV_)).normalized();
            auto color=QColor::fromRgb(SphericalRaster::sampleDirection(source,sample));
            editLayer_.setPixelColor(x,y,color); composite_.setPixelColor(x,y,color);
            if(start<0)start=x;
        }
        if(start>=0)dirty+=QRect(start,y,source.width()-start,1);
    }
    partialTextureDirty_+=dirty; revision_=nextRevision_++;setModified(revision_!=savedRevision_);resetMesh();
    emit statusMessage(tr("Деформация сетки применена. Ctrl+Z — отменить."));
}

void SphereView::resetLine() { linePoints_.clear(); update(); }
void SphereView::straightenLine() {
    if(mode_!=Mode::Straighten || linePoints_.size()<3 || !hasImage()) {
        emit statusMessage(tr("Укажите минимум три точки линии.")); return;
    }
    const auto a=linePoints_.front(), b=linePoints_.back();
    const auto cross=QVector3D::crossProduct(a,b);
    const float length=std::acos(clampf(QVector3D::dotProduct(a,b),-1,1));
    if(cross.length()<0.001f || length>2.6f) { emit statusMessage(tr("Выберите более короткий участок линии.")); return; }
    const auto n=cross.normalized(), t=QVector3D::crossProduct(n,a).normalized();
    std::vector<std::pair<float,float>> samples;
    float maxOffset=0;
    for(const auto &d:linePoints_) {
        float x=std::atan2(QVector3D::dotProduct(d,t),QVector3D::dotProduct(d,a));
        float y=std::asin(clampf(QVector3D::dotProduct(d,n),-1,1));
        if(!samples.empty() && x<=samples.back().first+0.00001f) {
            emit statusMessage(tr("Точки должны идти последовательно от начала к концу.")); return;
        }
        samples.emplace_back(x,y); maxOffset=std::max(maxOffset,std::abs(y));
    }
    samples.front()={0,0}; samples.back()={length,0};
    if(maxOffset<0.00001f || toolStrength_<=0) { resetLine(); return; }
    const float radius=std::max(float(brushRadius_)*rad,2.f*maxOffset+0.001f);
    if(radius>1.2f) {emit statusMessage(tr("Слишком сильное искривление. Разделите линию на участки."));return;}
    const QImage source=composite_; pushUndo();
    QRegion dirty;
    for(int y=0;y<source.height();++y) {
        int start=-1;
        for(int x=0;x<source.width();++x) {
            auto d=SphericalRaster::pixelDirection(x,y,source.width(),source.height());
            float along=std::atan2(QVector3D::dotProduct(d,t),QVector3D::dotProduct(d,a));
            float across=std::asin(clampf(QVector3D::dotProduct(d,n),-1,1));
            if(along<=0 || along>=length || std::abs(across)>=radius) {
                if(start>=0){dirty+=QRect(start,y,x-start,1);start=-1;} continue;
            }
            auto hi=std::upper_bound(samples.begin(),samples.end(),along,[](float v,const auto &p){return v<p.first;});
            if(hi==samples.end()||hi==samples.begin()) continue;
            auto lo=hi-1;
            float f=(along-lo->first)/(hi->first-lo->first);
            float offset=lo->second+(hi->second-lo->second)*f;
            float desired=offset*(1-float(toolStrength_));
            float original=across;
            if(across<=desired) original=-radius+(across+radius)*(offset+radius)/(desired+radius);
            else original=offset+(across-desired)*(radius-offset)/(radius-desired);
            auto direction=(a*std::cos(along)+t*std::sin(along))*std::cos(original)+n*std::sin(original);
            auto color=QColor::fromRgb(SphericalRaster::sampleDirection(source,direction));
            editLayer_.setPixelColor(x,y,color); composite_.setPixelColor(x,y,color);
            if(start<0)start=x;
        }
        if(start>=0)dirty+=QRect(start,y,source.width()-start,1);
    }
    partialTextureDirty_+=dirty; revision_=nextRevision_++; setModified(revision_!=savedRevision_);
    resetLine(); emit statusMessage(tr("Линия выпрямлена. Ctrl+Z — отменить."));
}

void SphereView::showPole(int pole) {
    if (!poleView_) { savedPitch_=pitch_; savedFov_=fov_; }
    poleView_=pole; pitch_=90.f*float(pole); fov_=90.f;
    cursorInside_=false; update();
    emit statusMessage(pole>0?tr("Зенит: сферические инструменты доступны, перетаскивание вращает вид."):tr("Надир: сферические инструменты доступны, перетаскивание вращает вид."));
}
void SphereView::showZenith(){showPole(1);}
void SphereView::showNadir(){showPole(-1);}
void SphereView::showHorizon(){
    pitch_=poleView_?savedPitch_:0.f;
    if(poleView_) fov_=savedFov_;
    poleView_=0; cursorInside_=false; update();
}
void SphereView::repairPole(){
    if(!poleView_ || !hasImage()){emit statusMessage(tr("Сначала выберите зенит или надир."));return;}
    if(toolStrength_<=0) return;
    const QImage source=composite_;
    const float radius=float(brushRadius_)*rad;
    const float strength=float(toolStrength_);
    const int w=source.width(),h=source.height();
    const int rows=std::min(h,int(std::ceil(radius*h/PI)));
    if(rows<1)return;
    pushUndo();
    // Blend azimuthal neighbours near the singularity; keep the outer cap unchanged.
    for(int j=0;j<rows;++j){
        int y=poleView_>0?j:h-1-j;
        float theta=float(PI)*(j+0.5f)/h;
        float f=clampf(1-theta/radius,0,1);
        float weight=strength*f*f*(3-2*f);
        if(weight<=0)continue;
        for(int x=0;x<w;++x){
            float rr=0,gg=0,bb=0;
            constexpr int taps=16;
            for(int k=0;k<taps;++k){
                float shift=(float(k)/(taps-1)-0.5f)*f*w;
                int sx=(x+int(std::round(shift))+w)%w;
                auto c=source.pixelColor(sx,y);rr+=c.redF();gg+=c.greenF();bb+=c.blueF();
            }
            auto c=source.pixelColor(x,y);
            auto out=QColor::fromRgbF(c.redF()*(1-weight)+rr/taps*weight,c.greenF()*(1-weight)+gg/taps*weight,c.blueF()*(1-weight)+bb/taps*weight,1);
            editLayer_.setPixelColor(x,y,out);composite_.setPixelColor(x,y,out);
        }
    }
    partialTextureDirty_+=QRect(0,poleView_>0?0:h-rows,w,rows);
    revision_=nextRevision_++;setModified(revision_!=savedRevision_);update();
    emit statusMessage(tr("Полюс сглажен. Ctrl+Z — отменить."));
}

void SphereView::smartSelect(const QVector3D &center,int operation){
    const auto u=QVector3D::crossProduct(std::abs(center.y())<0.9f?QVector3D(0,1,0):QVector3D(1,0,0),center).normalized();
    const auto v=QVector3D::crossProduct(center,u).normalized();
    const float extent=std::tan(std::clamp(fov_*0.5f,15.f,55.f)*rad);
    const QImage source=composite_;
    const auto request=++selectionRequest_,doc=documentId_,rev=revision_;
    const QString path=QCoreApplication::applicationDirPath()+"/models/sam_point.onnx";
    auto *watcher=new QFutureWatcher<AiEngine::Result>(this);
    connect(watcher,&QFutureWatcher<AiEngine::Result>::finished,this,[=,this]{
        auto result=watcher->result();watcher->deleteLater();
        if(request!=selectionRequest_||doc!=documentId_||rev!=revision_)return;
        if(!result.error.isEmpty()||result.image.isNull()){emit statusMessage(result.error);return;}
        if(operation==0||aiMask_.isNull()){aiMask_=QImage(source.size(),QImage::Format_Grayscale8);aiMask_.fill(0);}
        const auto mask=result.image;
        for(int y=0;y<source.height();++y)for(int x=0;x<source.width();++x){
            auto d=SphericalRaster::pixelDirection(x,y,source.width(),source.height());
            float z=QVector3D::dotProduct(d,center);if(z<=0)continue;
            float px=QVector3D::dotProduct(d,u)/z/extent,py=QVector3D::dotProduct(d,v)/z/extent;
            if(std::abs(px)>=1||std::abs(py)>=1)continue;
            int mx=std::clamp(int((px+1)*0.5f*mask.width()),0,mask.width()-1);
            int my=std::clamp(int((1-py)*0.5f*mask.height()),0,mask.height()-1);
            if(mask.constScanLine(my)[mx]>127)aiMask_.scanLine(y)[x]=operation<0?0:255;
        }
        hasAiSelection_=true;fullMaskDirty_=true;update();emit statusMessage(tr("Умное выделение завершено."));
    });
    emit statusMessage(tr("SAM: выделение объекта…"));
    watcher->setFuture(QtConcurrent::run([=]{
        QImage patch(1024,1024,QImage::Format_RGB32);
        for(int y=0;y<1024;++y)for(int x=0;x<1024;++x){
            auto d=(center+extent*((2.f*(x+0.5f)/1024-1)*u+(1-2.f*(y+0.5f)/1024)*v)).normalized();
            patch.setPixel(x,y,SphericalRaster::sampleDirection(source,d));
        }
        return AiEngine::segment(path,patch);
    }));
}

void SphereView::showSeam(){
    showHorizon();pitch_=0; yaw_=180;cursorInside_=false;update();
}
void SphereView::smartSeam(){
    if(!hasImage()||toolStrength_<=0)return;
    pushUndo();
    auto dirty=SphericalAI::smartSeam(editLayer_,composite_,std::max(2,int(brushRadius_*baseImage_.width()/360)),toolStrength_);
    if(dirty.isEmpty())return;
    partialTextureDirty_+=dirty;revision_=nextRevision_++;setModified(revision_!=savedRevision_);
    showSeam();emit statusMessage(tr("Умный шов: совмещение и цветокоррекция. Ctrl+Z — отменить."));
}
void SphereView::selectSeamForAi(){
    if(!hasImage())return;
    setMode(Mode::AiInpaint);
    clearAiSelection();
    aiMask_=QImage(baseImage_.size(),QImage::Format_Grayscale8);aiMask_.fill(0);
    const int half=std::clamp(int(brushRadius_*baseImage_.width()/360),1,std::max(1,std::min(256,baseImage_.width()/4)));
    const int height=std::min(768,baseImage_.height());
    const int top=(baseImage_.height()-height)/2;
    for(int y=top;y<top+height;++y)for(int d=0;d<half;++d){
        aiMask_.scanLine(y)[d]=255;aiMask_.scanLine(y)[baseImage_.width()-1-d]=255;
    }
    hasAiSelection_=true;fullMaskDirty_=true;showSeam();
    emit statusMessage(tr("Центральный участок шва выделен. Нажмите «Применить ИИ»."));
}

void SphereView::previewSeam(){
    if(!hasImage()||toolStrength_<=0)return;
    QImage layer=editLayer_, image=composite_;
    auto dirty=SphericalAI::smartSeam(layer,image,std::max(2,int(brushRadius_*baseImage_.width()/360)),toolStrength_);
    if(dirty.isEmpty())return;
    showSeam();
    // Modal comparison keeps editing and saving disabled until a decision.
    QImage original=composite_;
    QMessageBox dialog(QMessageBox::Question,tr("Предпросмотр шва"),tr("Сравните результат на сфере."),QMessageBox::NoButton,this);
    auto *toggle=dialog.addButton(tr("До / После"),QMessageBox::ActionRole);
    auto *apply=dialog.addButton(tr("Применить"),QMessageBox::AcceptRole);
    dialog.addButton(tr("Отмена"),QMessageBox::RejectRole);
    bool after=true;
    composite_=image;fullTextureDirty_=true;update();
    connect(toggle,&QAbstractButton::clicked,&dialog,[&]{after=!after;composite_=after?image:original;fullTextureDirty_=true;update();});
    dialog.exec();
    composite_=original;fullTextureDirty_=true;
    if(dialog.clickedButton()==apply){
        pushUndo();editLayer_=layer;composite_=image;revision_=nextRevision_++;setModified(revision_!=savedRevision_);
    }
    update();
}

void SphereView::diagnosePanorama(){
    if(!hasImage())return;
    clearDiagnostics();
    const QImage img=composite_.scaled(1024,512,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    struct Issue{QString name;int x,y;double score;};
    QVector<Issue> issues;
    auto gray=[&](int x,int y){return qGray(img.pixel((x+1024)%1024,std::clamp(y,0,511)));};
    for(int y=16;y<512;y+=32){
        double seam=0,normal=0;int n=0;
        for(int j=std::max(0,y-16);j<std::min(512,y+16);++j){
            seam+=std::abs(gray(0,j)-gray(1023,j));
            normal+=(std::abs(gray(0,j)-gray(1,j))+std::abs(gray(1023,j)-gray(1022,j)))*0.5;
            ++n;
        }
        if(seam/n>18 && seam>2.5*(normal+n))issues.push_back({tr("Перепад на шве"),0,y,seam/n});
    }
    for(int y=32;y<480;y+=64)for(int x=32;x<1024;x+=64){
        double edge=0,lap=0;int n=0;
        for(int j=y-24;j<y+24;j+=2)for(int i=x-24;i<x+24;i+=2){
            int c=gray(i,j);
            edge+=std::abs(gray(i+1,j)-gray(i-1,j))+std::abs(gray(i,j+1)-gray(i,j-1));
            lap+=std::abs(4*c-gray(i+1,j)-gray(i-1,j)-gray(i,j+1)-gray(i,j-1));++n;
        }
        if(edge/n>4 && lap/(edge+1)<0.18)issues.push_back({tr("Возможное размытие"),x,y,edge/(lap+1)});
    }
    // Estimate a dominant sinusoidal edge near the equator. A tilted
    // great circle projects approximately as a sinusoid for small tilts.
    double aa=0,bb=0,energy=0;int valid=0;
    for(int x=8;x<1024;x+=16){
        int bestY=256,best=0;
        for(int y=192;y<=320;++y){
            int g=std::abs(gray(x,y+2)-gray(x,y-2));
            if(g>best){best=g;bestY=y;}
        }
        if(best<35)continue;
        double angle=x*360.0/1024*rad;
        aa+=(bestY-256)*std::sin(angle);bb+=(bestY-256)*std::cos(angle);
        energy+=(bestY-256)*(bestY-256);++valid;
    }
    if(valid>=40){
        aa*=2.0/valid;bb*=2.0/valid;
        double amplitude=std::hypot(aa,bb);
        if(amplitude>9 && amplitude*amplitude*valid/2>energy*0.65){
            for(int x=128;x<1024;x+=256){
                double angle=x*360.0/1024*rad;
                issues.push_back({tr("Возможный наклон горизонта"),x,int(256+aa*std::sin(angle)+bb*std::cos(angle)),amplitude*180/512});
            }
        }
    }
    // Compare directional gradients after compensating for spherical
    // longitude compression. This is a heuristic, not object recognition.
    for(int y: {16,32,479,495}){
        double latitude=(90-y*180.0/512)*rad;
        int dx=std::clamp(int(std::lround(1/std::max(0.08,std::cos(latitude)))),1,12);
        for(int x=64;x<1024;x+=128){
            double gx=0,gy=0;int n=0;
            for(int j=y-6;j<=y+6;j+=2)for(int i=x-48;i<=x+48;i+=4){
                gx+=std::abs(gray(i+dx,j)-gray(i-dx,j));
                gy+=std::abs(gray(i,j+1)-gray(i,j-1));++n;
            }
            if(gy/n>8 && gx<gy*0.22)issues.push_back({tr("Возможное растяжение полюса"),x,y,gy/(gx+1)});
        }
    }
    diagnosticDocument_=documentId_;diagnosticRevision_=revision_;
    for(const auto &i:issues){
        QColor color= i.name==tr("Перепад на шве")?QColor(255,80,70):
            i.name==tr("Возможное размытие")?QColor(255,190,40):
            i.name==tr("Возможный наклон горизонта")?QColor(70,210,255):QColor(220,100,255);
        diagnosticMarks_.push_back({SphericalRaster::pixelDirection(i.x,i.y,1024,512),color,i.name});
    }
    update();
    if(issues.isEmpty()){emit statusMessage(tr("Диагностика: явных перепадов шва и подозрительного размытия не найдено."));return;}
    QStringList choices;
    for(const auto &i:issues)choices<<tr("%1 — долгота %2°, широта %3°").arg(i.name).arg(i.x*360.0/1024-180,0,'f',1).arg(90-i.y*180.0/512,0,'f',1);
    bool ok=false;
    QString choice=QInputDialog::getItem(this,tr("Диагностика панорамы"),tr("Подозрительные области (эвристическая оценка). Выберите область для просмотра:"),choices,0,false,&ok);
    if(!ok)return;
    int index=choices.indexOf(choice);if(index<0)return;
    const auto i=issues[index];
    showHorizon();yaw_=180.f-i.x*360.f/1024;pitch_=i.y*180.f/512-90.f;fov_=55;update();
    emit statusMessage(i.name);
}

void SphereView::clearDiagnostics(){ diagnosticMarks_.clear(); update(); }

bool SphereView::prepareObjectRemoval(){
    if(!hasAiSelection_||aiMask_.isNull())return false;
    // Expand the mask slightly to include antialiased object boundaries.
    const QImage original=aiMask_;
    const int w=original.width(),h=original.height();
    const int radius=std::clamp(w/1024,2,12);
    QImage expanded=original;
    for(int y=0;y<h;++y){
        auto *dst=expanded.scanLine(y);
        const auto *src=original.constScanLine(y);
        for(int x=0;x<w;++x)if(src[x]>127){
            for(int d=-radius;d<=radius;++d)dst[(x+d+w)%w]=255;
        }
    }
    const QImage horizontal=expanded;
    for(int y=0;y<h;++y){
        auto *dst=expanded.scanLine(y);
        for(int j=std::max(0,y-radius);j<=std::min(h-1,y+radius);++j){
            const auto *src=horizontal.constScanLine(j);
            for(int x=0;x<w;++x)dst[x]=std::max(dst[x],src[x]);
        }
    }
    ++selectionRequest_;
    aiMask_=expanded;fullMaskDirty_=true;
    setMode(Mode::AiInpaint);
    update();return true;
}

void SphereView::autoLevelHorizon(){
    if(!hasImage())return;
    const QImage small=composite_.scaled(1024,512,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    // Fit a great-circle plane to strong near-equatorial horizontal edges.
    struct Point { double a,b,z; };
    std::vector<Point> points;
    for(int x=8;x<1024;x+=16){
        int best=0,by=256;
        for(int y=170;y<=342;++y){
            int g=0;
            for(int dx=-3;dx<=3;++dx)
                g+=std::abs(qGray(small.pixel(x+dx,y+2))-qGray(small.pixel(x+dx,y-2)));
            if(g>best){best=g;by=y;}
        }
        if(best<245)continue;
        double lon=(x+0.5)*2*PI/1024-PI;
        double lat=PI/2-(by+0.5)*PI/512;
        points.push_back({std::sin(lon),std::cos(lon),std::tan(lat)});
    }
    double a=0,b=0;
    int count=0;
    for(int pass=0;pass<4;++pass){
        double aa=0,ab=0,bb=0,az=0,bz=0;count=0;
        for(const auto &p:points){
            if(pass && std::abs(p.z-a*p.a-b*p.b)>0.065)continue;
            aa+=p.a*p.a;ab+=p.a*p.b;bb+=p.b*p.b;az+=p.a*p.z;bz+=p.b*p.z;++count;
        }
        double det=aa*bb-ab*ab;
        if(count<24||det<1e-6)break;
        a=(az*bb-bz*ab)/det;b=(bz*aa-az*ab)/det;
    }
    if(count<24||count<double(points.size())*0.65){
        QMessageBox::information(this,tr("Горизонт"),tr("Не удалось надёжно определить горизонт. Панорама не изменена."));return;
    }
    QVector3D normal(float(-a),1.f,float(b));normal.normalize();
    double tilt=std::acos(std::clamp(double(normal.y()),-1.0,1.0))/rad;
    if(tilt<0.25){emit statusMessage(tr("Заметного наклона горизонта не найдено."));return;}
    if(tilt>25){emit statusMessage(tr("Слишком большой или недостоверный наклон. Коррекция отменена."));return;}
    bool ok=false;
    double percent=QInputDialog::getDouble(this,tr("Выравнивание горизонта"),
        tr("Оценка наклона: %1°. Сила коррекции (%):").arg(tilt,0,'f',1),100,0,100,0,&ok);
    if(!ok||percent<=0)return;
    const QQuaternion rotation=QQuaternion::slerp(QQuaternion(),QQuaternion::rotationTo(QVector3D(0,1,0),normal),float(percent/100));
    const QImage original=composite_;
    QImage result(original.size(),QImage::Format_RGBA8888);
    if(result.isNull())return;
    for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
        auto d=SphericalRaster::pixelDirection(x,y,result.width(),result.height());
        result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,rotation.rotatedVector(d))));
    }
    QMessageBox dialog(QMessageBox::Question,tr("Горизонт"),tr("Проверьте результат на сфере."),QMessageBox::NoButton,this);
    auto *toggle=dialog.addButton(tr("До / После"),QMessageBox::ActionRole);
    auto *apply=dialog.addButton(tr("Применить"),QMessageBox::AcceptRole);
    dialog.addButton(tr("Отмена"),QMessageBox::RejectRole);
    bool after=true;
    composite_=result;fullTextureDirty_=true;update();
    connect(toggle,&QPushButton::clicked,&dialog,[&]{after=!after;composite_=after?result:original;fullTextureDirty_=true;update();});
    dialog.exec();
    composite_=original;fullTextureDirty_=true;
    if(dialog.clickedButton()==apply){
        pushUndo();editLayer_=result;composite_=result;
        clearAiSelection();clearDiagnostics();resetMesh();roundCenter_.reset();roundContour_.clear();linePoints_.clear();
        revision_=nextRevision_++;setModified(revision_!=savedRevision_);
    }
    update();
}

void SphereView::localColorCorrection(){
    if(!hasImage()||!hasAiSelection_||aiMask_.isNull()){
        QMessageBox::information(this,tr("Цветокоррекция"),tr("Сначала выделите объект умным выделением или кистью ИИ."));return;
    }
    const QImage original=composite_, mask=aiMask_;
    const bool showMask=hasAiSelection_;
    ++selectionRequest_;
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Локальная цветокоррекция"));
    auto *layout=new QFormLayout(&dialog);
    QSlider *sliders[6];
    const QString names[]={tr("Яркость"),tr("Контраст"),tr("Насыщенность"),tr("Температура"),tr("Тени"),tr("Света")};
    for(int i=0;i<6;++i){
        sliders[i]=new QSlider(Qt::Horizontal,&dialog);
        sliders[i]->setRange(-100,100);sliders[i]->setValue(0);
        layout->addRow(names[i],sliders[i]);
    }
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);
    layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);
    layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QImage corrected=original;
    auto render=[&]{
        corrected=original;
        float v[6];for(int i=0;i<6;++i)v[i]=sliders[i]->value()/100.f;
        for(int y=0;y<original.height();++y){
            const auto *m=mask.constScanLine(y);
            for(int x=0;x<original.width();++x){
                if(!m[x])continue;
                auto c=original.pixelColor(x,y);
                float rgb[]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                float lum=0.2126f*rgb[0]+0.7152f*rgb[1]+0.0722f*rgb[2];
                float tone=v[0]*0.25f+v[4]*0.35f*(1-lum)*(1-lum)+v[5]*0.35f*lum*lum;
                float weight=m[x]/255.f;
                for(int k=0;k<3;++k){
                    float z=(rgb[k]-lum)*(1+v[2])+lum;
                    z=(z-0.5f)*(1+v[1])+0.5f+tone;
                    z+=v[3]*0.12f*(k==0?1.f:k==2?-1.f:0.f);
                    rgb[k]+=weight*(std::clamp(z,0.f,1.f)-rgb[k]);
                }
                corrected.setPixelColor(x,y,QColor::fromRgbF(rgb[0],rgb[1],rgb[2],c.alphaF()));
            }
        }
        composite_=before->isChecked()?original:corrected;fullTextureDirty_=true;update();
    };
    const bool gpuPreview=isValid() && shader_ && shader_->isLinked();
    auto preview=[&]{
        if(!gpuPreview){render();return;}
        for(int i=0;i<6;++i)colorValues_[i]=sliders[i]->value()/100.f;
        colorPreview_=!before->isChecked();update();
    };
    for(auto *slider:sliders)connect(slider,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    hasAiSelection_=false;update();
    int decision=dialog.exec();
    colorPreview_=false;
    if(decision==QDialog::Accepted){
        bool gpuApplied=false;
        QString gpuError;
        if(gpuPreview && context() && isValid()){
            GpuImageProcessor::GpuImageProcessor::Grade grade;
            grade.brightness=sliders[0]->value()/100.f;
            grade.contrast=sliders[1]->value()/100.f;
            grade.saturation=sliders[2]->value()/100.f;
            grade.temperature=sliders[3]->value()/100.f;
            grade.shadows=sliders[4]->value()/100.f;
            grade.highlights=sliders[5]->value()/100.f;
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(original,mask,true,grade,&corrected,&gpuError,2048);
            doneCurrent();
        }
        if(!gpuApplied){
            render();
            if(gpuPreview)emit statusMessage(tr("Локальная коррекция: CPU-режим (%1)").arg(gpuError));
        }else emit statusMessage(tr("Локальная цветокоррекция обработана на GPU тайлами."));
    }
    composite_=original;hasAiSelection_=showMask;fullTextureDirty_=true;
    if(decision==QDialog::Accepted && corrected!=original){
        pushUndo();
        for(int y=0;y<original.height();++y){
            const auto *m=mask.constScanLine(y);
            for(int x=0;x<original.width();++x)if(m[x]){
                auto c=corrected.pixelColor(x,y);
                if(c!=original.pixelColor(x,y))editLayer_.setPixelColor(x,y,c);
            }
        }
        composite_=corrected;revision_=nextRevision_++;setModified(revision_!=savedRevision_);
        clearAiSelection();
    }
    update();
}

void SphereView::roundFromSelection(){
    if(!hasImage()||!hasAiSelection_||aiMask_.isNull()){
        emit statusMessage(tr("Сначала выделите объект кистью или MobileSAM."));return;
    }
    bool ok=false;
    const QStringList options={QStringLiteral("8"),QStringLiteral("16"),QStringLiteral("32"),QStringLiteral("64"),QStringLiteral("128")};
    int n=QInputDialog::getItem(this,tr("Округление по выделению"),tr("Количество точек контура:"),options,2,false,&ok).toInt();
    if(!ok||n<8)return;
    const QImage mask=aiMask_.scaled(2048,1024,Qt::IgnoreAspectRatio,Qt::SmoothTransformation).convertToFormat(QImage::Format_Grayscale8);
    const int w=mask.width(),h=mask.height();
    QVector3D sum;double weight=0;
    for(int y=0;y<h;++y){
        float area=std::sin(PI*(y+0.5f)/h);
        const auto *row=mask.constScanLine(y);
        for(int x=0;x<w;++x)if(row[x]>127){
            sum+=SphericalRaster::pixelDirection(x,y,w,h)*area;weight+=area;
        }
    }
    if(weight<1||sum.length()/weight<0.65){
        emit statusMessage(tr("Выделение пустое или слишком большое для округления."));return;
    }
    const QVector3D c=sum.normalized();
    const QVector3D u=QVector3D::crossProduct(std::abs(c.y())<0.9f?QVector3D(0,1,0):QVector3D(1,0,0),c).normalized();
    const QVector3D v=QVector3D::crossProduct(c,u).normalized();
    std::vector<double> radii(n,0.0);
    for(int y=0;y<h;++y){
        const auto *row=mask.constScanLine(y);
        for(int x=0;x<w;++x)if(row[x]>127){
            if(row[(x+w-1)%w]>127 && row[(x+1)%w]>127 &&
                mask.constScanLine(std::max(0,y-1))[x]>127 &&
                mask.constScanLine(std::min(h-1,y+1))[x]>127)continue;
            auto d=SphericalRaster::pixelDirection(x,y,w,h);
            double r=std::acos(clampf(QVector3D::dotProduct(c,d),-1,1));
            if(r>PI/3){emit statusMessage(tr("Объект слишком велик для радиального округления."));return;}
            double a=std::atan2(QVector3D::dotProduct(d,v),QVector3D::dotProduct(d,u));
            int k=(int(std::lround(a*n/(2*PI)))%n+n)%n;
            radii[k]=std::max(radii[k],r);
        }
    }
    int populated=0;for(double r:radii)if(r>0.001)++populated;
    if(populated<n/2){emit statusMessage(tr("Недостаточно точек контура. Выберите меньше точек или уточните маску."));return;}
    const auto raw=radii;
    for(int k=0;k<n;++k)if(radii[k]<=0.001){
        int l=1,r=1;while(raw[(k+n-l)%n]<=0.001)++l;while(raw[(k+r)%n]<=0.001)++r;
        radii[k]=(raw[(k+n-l)%n]*r+raw[(k+r)%n]*l)/(l+r);
    }
    const auto filled=radii;
    setMode(Mode::RoundObject);
    roundCenter_=c;
    for(int k=0;k<n;++k){
        double a=k*2*PI/n;
        double r=(filled[(k+n-1)%n]+2*filled[k]+filled[(k+1)%n])/4;
        roundContour_.append((c*float(std::cos(r))+(u*float(std::cos(a))+v*float(std::sin(a)))*float(std::sin(r))).normalized());
    }
    clearAiSelection();update();
    emit statusMessage(tr("Центр и %1 точек готовы. Настройте силу и нажмите «Применить округление».").arg(n));
}

void SphereView::manualLevelHorizon(){
    if(!hasImage()||levelPreview_)return;
    setMode(Mode::Navigate);showHorizon();
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    const bool maskVisible=hasAiSelection_;hasAiSelection_=false;
    ++selectionRequest_;
    auto *dialog=new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("Смещение текстуры по сфере"));
    auto *layout=new QFormLayout(dialog);
    auto *hint=new QLabel(tr("ЛКМ — смещение текстуры; Shift+ЛКМ — крен; ПКМ — осмотр."),dialog);
    hint->setWordWrap(true);layout->addRow(hint);
    QSlider *sliders[3];
    const QString labels[]={tr("Наклон X"),tr("Поворот Y"),tr("Крен Z")};
    for(int i=0;i<3;++i){
        sliders[i]=new QSlider(Qt::Horizontal,dialog);sliders[i]->setRange(-1800,1800);
        sliders[i]->setValue(0);layout->addRow(labels[i],sliders[i]);
    }
    auto *reset=new QPushButton(tr("Сбросить"),dialog);layout->addRow(reset);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,dialog);layout->addRow(buttons);
    levelRotation_=QQuaternion();levelPreview_=true;update();
    auto refresh=[this,x=sliders[0],y=sliders[1],z=sliders[2]]{
        levelRotation_=QQuaternion::fromEulerAngles(x->value()/10.f,y->value()/10.f,z->value()/10.f);update();
    };
    for(auto *slider:sliders)connect(slider,&QSlider::valueChanged,dialog,[refresh](int){refresh();});
    connect(this,&SphereView::levelRotationChanged,dialog,[this,x=sliders[0],y=sliders[1],z=sliders[2]]{
        const auto a=levelRotation_.toEulerAngles();
        const QSignalBlocker bx(x),by(y),bz(z);
        x->setValue(qRound(a.x()*10));y->setValue(qRound(a.y()*10));z->setValue(qRound(a.z()*10));
    });
    connect(reset,&QPushButton::clicked,dialog,[x=sliders[0],y=sliders[1],z=sliders[2]]{x->setValue(0);y->setValue(0);z->setValue(0);});
    connect(buttons,&QDialogButtonBox::accepted,dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
    connect(dialog,&QDialog::finished,this,[=,this](int decision){
        auto rotation=levelRotation_;levelPreview_=false;levelDragging_=false;
        if(doc!=documentId_||rev!=revision_){update();return;}
        hasAiSelection_=maskVisible;
        if(decision==QDialog::Accepted && !rotation.isIdentity()){
            QImage result(original.size(),QImage::Format_RGBA8888);
            if(!result.isNull()){
                for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
                    auto d=SphericalRaster::pixelDirection(x,y,result.width(),result.height());
                    result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,rotation.rotatedVector(d))));
                }
                pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;
                revision_=nextRevision_++;setModified(revision_!=savedRevision_);
                clearAiSelection();clearDiagnostics();
                emit statusMessage(tr("Ориентация сферы применена. Сохраните панораму."));
            }
        }
        update();
    });
    dialog->show();
}

void SphereView::stretchPoleTexture(bool cylindrical){
    if(!hasImage()||levelPreview_||poleStretchPreview_)return;
    setMode(Mode::Navigate);
    if(cylindrical)showZenith();else showHorizon();
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    auto *dialog=new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(cylindrical?tr("Раскрытие и сжатие полюса"):tr("Натяжение текстуры от полюса"));
    auto *layout=new QFormLayout(dialog);
    auto *slider=new QSlider(Qt::Horizontal,dialog);
    slider->setRange(cylindrical?-100:-900,cylindrical?100:900);slider->setValue(0);
    auto *pole=new QComboBox(dialog);pole->addItems({tr("Зенит (верх)"),tr("Надир (низ)")});
    if(cylindrical){slider->setRange(0,100);layout->addRow(tr("Полюс"),pole);}else pole->hide();
    auto *operation=new QComboBox(dialog);operation->addItems({tr("Раскрытие"),tr("Сжатие")});
    if(cylindrical)layout->addRow(tr("Режим"),operation);else operation->hide();
    layout->addRow(cylindrical?tr("Сила (%)"):tr("К надиру / к зениту"),slider);
    auto *extent=new QSpinBox(dialog);extent->setRange(10,90);extent->setValue(90);extent->setSuffix(QStringLiteral("°"));
    if(cylindrical)layout->addRow(tr("Высота области от полюса"),extent);else extent->hide();
    auto *label=new QLabel(tr("0°"),dialog);layout->addRow(label);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,dialog);layout->addRow(buttons);
    poleStretch_=0;poleOpening_=true;poleCylinder_=cylindrical;poleCylinderExtent_=0.5f;poleStretchPreview_=true;update();
    connect(operation,&QComboBox::currentIndexChanged,dialog,[this](int index){poleOpening_=index==0;update();});
    connect(extent,&QSpinBox::valueChanged,dialog,[this](int value){poleCylinderExtent_=value/180.f;update();});
    connect(slider,&QSlider::valueChanged,dialog,[=,this](int value){
        poleStretch_=cylindrical?(pole->currentIndex()==0?1.f:-1.f)*value/100.f:value/1800.f;label->setText(cylindrical?QString::number(value)+QStringLiteral("%"):QString::number(value/10.0,'f',1)+QStringLiteral("°"));update();
    });
    connect(pole,&QComboBox::currentIndexChanged,dialog,[=,this](int index){
        if(!cylindrical)return;
        poleStretch_=(index==0?1.f:-1.f)*slider->value()/100.f;
        if(index==0)showZenith();else showNadir();
        update();
    });
    connect(buttons,&QDialogButtonBox::accepted,dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
    connect(dialog,&QDialog::finished,this,[=,this](int decision){
        float shift=poleStretch_;const float cap=poleCylinderExtent_;const bool opening=poleOpening_;poleStretchPreview_=false;poleCylinder_=false;
        if(decision==QDialog::Accepted && doc==documentId_ && rev==revision_ && std::abs(shift)>0.00001f){
            QImage result;
            // Render into a separate framebuffer; never sample the render target.
            if(isValid() && context()){
                makeCurrent();
                GLint maxSize=0,oldFbo=0,oldViewport[4]={};
                glGetIntegerv(GL_MAX_TEXTURE_SIZE,&maxSize);
                glGetIntegerv(GL_FRAMEBUFFER_BINDING,&oldFbo);
                glGetIntegerv(GL_VIEWPORT,oldViewport);
                if(original.width()<=maxSize && original.height()<=maxSize){
                    QOpenGLShaderProgram program;
                    const char *vs=R"(#version 330 core
out vec2 uv;
void main(){
    vec2 p=vec2((gl_VertexID==1)?3.0:-1.0,(gl_VertexID==2)?3.0:-1.0);
    uv=p*0.5+0.5;gl_Position=vec4(p,0,1);
})";
                    const char *fs=R"(#version 330 core
in vec2 uv;out vec4 color;
uniform sampler2D sourceImage;uniform float shift;uniform bool cylindrical;uniform float extent;uniform bool opening;
float polarMap(float v,float shift,float extent){
    float d=shift>=0.0?v:1.0-v;
    if(d>=extent)return v;
    float t=d/extent;
    float q=t+(opening?-0.98:2.0)*abs(shift)*t*(1.0-t)*(1.0-t);
    return shift>=0.0?q*extent:1.0-q*extent;
}
void main(){
    float v=cylindrical?polarMap(uv.y,shift,extent):uv.y+shift;
    color=(v<0.0||v>1.0)?vec4(30.0/255.0,30.0/255.0,30.0/255.0,1):texture(sourceImage,vec2(uv.x,v));
})";
                    if(program.addShaderFromSourceCode(QOpenGLShader::Vertex,vs)&&
                       program.addShaderFromSourceCode(QOpenGLShader::Fragment,fs)&&program.link()){
                        glActiveTexture(GL_TEXTURE0);uploadTexture();
                        QOpenGLFramebufferObject fbo(original.size(),QOpenGLFramebufferObject::NoAttachment,GL_TEXTURE_2D,GL_RGBA8);
                        if(fbo.isValid()&&fbo.bind()){
                            GLboolean depth=glIsEnabled(GL_DEPTH_TEST),blend=glIsEnabled(GL_BLEND),scissor=glIsEnabled(GL_SCISSOR_TEST);
                            glDisable(GL_DEPTH_TEST);glDisable(GL_BLEND);glDisable(GL_SCISSOR_TEST);
                            glViewport(0,0,original.width(),original.height());
                            QOpenGLVertexArrayObject vao;vao.create();vao.bind();
                            program.bind();glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,texture_);
                            program.setUniformValue("sourceImage",0);program.setUniformValue("shift",shift);
                            program.setUniformValue("opening",opening);program.setUniformValue("cylindrical",cylindrical);program.setUniformValue("extent",cap);
                            glDrawArrays(GL_TRIANGLES,0,3);
                            result=QImage(original.size(),QImage::Format_RGBA8888);
                            if(!result.isNull()){
                                glPixelStorei(GL_PACK_ALIGNMENT,1);
                                glReadPixels(0,0,result.width(),result.height(),GL_RGBA,GL_UNSIGNED_BYTE,result.bits());
                                if(glGetError()!=GL_NO_ERROR)result=QImage();
                            }
                            program.release();vao.release();
                            if(depth)glEnable(GL_DEPTH_TEST);if(blend)glEnable(GL_BLEND);if(scissor)glEnable(GL_SCISSOR_TEST);
                        }
                    }
                }
                glBindFramebuffer(GL_FRAMEBUFFER,GLuint(oldFbo));
                glViewport(oldViewport[0],oldViewport[1],oldViewport[2],oldViewport[3]);
                doneCurrent();
            }
            const bool gpuDone=!result.isNull();
            if(!gpuDone){
                result=QImage(original.size(),QImage::Format_RGBA8888);
                if(!result.isNull()){
                    result.fill(QColor(30,30,30));
                    for(int y=0;y<result.height();++y){
                        float v=(y+0.5f)/result.height();
                        if(cylindrical){float d=shift>=0?v:1-v;if(d<cap){float t=d/cap;float q=t+(opening?-0.98f:2.0f)*std::abs(shift)*t*(1-t)*(1-t);v=shift>=0?q*cap:1-q*cap;}}else v+=shift;
                        if(v<0||v>1)continue;
                        for(int x=0;x<result.width();++x){
                            float lon=((x+0.5f)/result.width()*2-1)*PI;
                            result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,sphereDir(lon,(0.5f-v)*PI))));
                        }
                    }
                }
            }
            if(!result.isNull()){
                emit statusMessage(gpuDone?tr("Натяжение: OpenGL"):tr("Натяжение: резервный CPU"));
                pushUndo();
                editLayer_=result;composite_=result;fullTextureDirty_=true;
                revision_=nextRevision_++;setModified(revision_!=savedRevision_);
                clearAiSelection();clearDiagnostics();
            }
        }
        update();
    });
    dialog->show();
}

void SphereView::convertProjection(){
    if(!hasImage()||projectionPreview_||levelPreview_||poleStretchPreview_||gradingPreview_)return;
    setMode(Mode::Navigate);showHorizon();
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    QDialog dialog(this);dialog.setWindowTitle(tr("Преобразование проекции в сферическую"));
    auto *layout=new QFormLayout(&dialog);
    auto *type=new QComboBox(&dialog);
    type->addItems({tr("Цилиндрическая (тангенс)"),tr("Сферическая (линейная)"),tr("Псевдосферическая (степенная)")});
    layout->addRow(tr("Исходная проекция"),type);
    auto *top=new QSpinBox(&dialog);auto *bottom=new QSpinBox(&dialog);
    for(auto *spin:{top,bottom}){spin->setRange(5,89);spin->setValue(60);spin->setSuffix(QStringLiteral("°"));}
    layout->addRow(tr("Угол выше горизонта"),top);layout->addRow(tr("Угол ниже горизонта"),bottom);
    auto *horizon=new QSpinBox(&dialog);horizon->setRange(1,99);horizon->setValue(60);horizon->setSuffix(QStringLiteral("%"));
    layout->addRow(tr("Горизонт исходника от верха"),horizon);
    auto *curve=new QDoubleSpinBox(&dialog);curve->setRange(0.2,5.0);curve->setSingleStep(0.1);curve->setValue(1.0);
    layout->addRow(tr("Кривая псевдосферы"),curve);
    auto *fill=new QCheckBox(tr("Заполнять отсутствующие полюса краевыми пикселями"),&dialog);layout->addRow(fill);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    auto sync=[&](){
        projectionType_=type->currentIndex();
        top->setMaximum(projectionType_==0?89:90);bottom->setMaximum(projectionType_==0?89:90);
        projectionTop_=top->value();projectionBottom_=bottom->value();
        projectionHorizon_=horizon->value()/100.f;projectionCurve_=float(curve->value());
        projectionFill_=fill->isChecked();curve->setEnabled(projectionType_==2);update();
    };
    connect(type,&QComboBox::currentIndexChanged,&dialog,[&](int){sync();});
    for(auto *spin:{top,bottom,horizon})connect(spin,&QSpinBox::valueChanged,&dialog,[&](int){sync();});
    connect(curve,&QDoubleSpinBox::valueChanged,&dialog,[&](double){sync();});
    connect(fill,&QCheckBox::toggled,&dialog,[&](bool){sync();});
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    projectionPreview_=true;sync();
    const int decision=dialog.exec();projectionPreview_=false;
    if(decision==QDialog::Accepted&&doc==documentId_&&rev==revision_){
        QImage result(original.size(),QImage::Format_RGBA8888);
        if(!result.isNull()){
            result.fill(QColor(31,31,31));
            const int w=result.width(),h=result.height();
            for(int y=0;y<h;++y){
                const double lat=(0.5-(y+0.5)/h)*180.0;
                const double limit=lat>=0?projectionTop_:projectionBottom_;
                if(std::abs(lat)>limit&&!projectionFill_)continue;
                const double a=std::min(std::abs(lat),limit);
                double t=projectionType_==0?std::tan(a*PI/180.0)/std::tan(limit*PI/180.0):a/limit;
                if(projectionType_==2)t=std::pow(t,projectionCurve_);
                const double v=lat>=0?projectionHorizon_*(1-t):projectionHorizon_+(1-projectionHorizon_)*t;
                const double sy=std::clamp(v*h-0.5,0.0,double(h-1));
                const int y0=int(sy),y1=std::min(h-1,y0+1);
                const double f=sy-y0;
                const uchar *a0=original.constScanLine(y0),*a1=original.constScanLine(y1);
                uchar *dst=result.scanLine(y);
                for(int x=0;x<w*4;++x)dst[x]=uchar(std::lround(a0[x]*(1-f)+a1[x]*f));
            }
            pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;
            revision_=nextRevision_++;setModified(revision_!=savedRevision_);
            clearAiSelection();clearDiagnostics();
            emit statusMessage(tr("Преобразование проекции завершено"));
        }
    }
    update();
}

void SphereView::colorGrading(){
    if(!hasImage()||levelPreview_||poleStretchPreview_||gradingPreview_)return;
    const QImage original=composite_,mask=aiMask_;
    const bool selected=hasAiSelection_&&!mask.isNull();
    ++selectionRequest_;
    QDialog dialog(this);dialog.setWindowTitle(tr("Цветокоррекция и уровни"));
    auto *layout=new QFormLayout(&dialog);
    auto *scope=new QCheckBox(tr("Только выделенная область"),&dialog);
    scope->setEnabled(selected);scope->setChecked(selected);layout->addRow(scope);
    auto *preset=new QComboBox(&dialog);
    preset->addItems({tr("Нейтральный"),tr("Естественный"),tr("HDR-стиль"),tr("Тёплый"),tr("Холодный"),tr("Кино"),tr("Зимний"),tr("Винтаж"),tr("Чёрно-белый")});
    layout->addRow(tr("Пресет"),preset);
    auto *hist=new QLabel(&dialog);hist->setMinimumSize(256,85);layout->addRow(hist);
    QSlider *sl[17];
    const QString names[]={tr("Чёрная точка"),tr("Белая точка"),tr("Гамма ×100"),tr("Яркость"),tr("Контраст"),tr("Насыщенность"),tr("Температура"),tr("Красный"),tr("Зелёный"),tr("Синий"),tr("Тени"),tr("Света"),tr("HDR — восстановление тонов"),tr("Локальный контраст"),tr("Dehaze — удаление дымки"),tr("Clarity — объём и средние детали"),tr("Texture — мелкая фактура")};
    const int defaults[]={0,255,100,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    for(int i=0;i<17;++i){
        sl[i]=new QSlider(Qt::Horizontal,&dialog);
        sl[i]->setRange(i<2?0:i==2?10:-100,i<2?255:i==2?300:100);
        sl[i]->setValue(defaults[i]);
        if(i==12)sl[i]->setToolTip(tr("Сжимает светлые тона и мягко поднимает детали в тенях."));
        if(i==13)sl[i]->setToolTip(tr("Усиливает локальные детали без сильного изменения общего контраста."));
        if(i==14)sl[i]->setToolTip(tr("Убирает воздушную дымку и повышает видимость дальних объектов."));
        if(i==15)sl[i]->setToolTip(tr("Подчёркивает объём и контраст средних деталей."));
        if(i==16)sl[i]->setToolTip(tr("Усиливает мелкую фактуру поверхностей."));
        layout->addRow(names[i],sl[i]);
    }
    auto *autoButton=new QPushButton(tr("Автоуровни"),&dialog);layout->addRow(autoButton);
    auto *reset=new QPushButton(tr("Сбросить"),&dialog);layout->addRow(reset);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    std::array<double,256> bins{};
    auto histogram=[&]{
        bins.fill(0);
        const int step=std::max(1,original.width()/2048);
        for(int y=0;y<original.height();y+=step){
            double area=std::sin(PI*(y+0.5)/original.height());
            for(int x=0;x<original.width();x+=step){
                double w=area*(scope->isChecked()?mask.constScanLine(y)[x]/255.0:1.0);
                auto c=original.pixelColor(x,y);
                int l=qBound(0,qRound(0.2126*c.red()+0.7152*c.green()+0.0722*c.blue()),255);
                bins[l]+=w;
            }
        }
        QPixmap pm(256,85);pm.fill(QColor(35,35,35));QPainter p(&pm);
        p.setPen(QColor(180,200,220));double peak=*std::max_element(bins.begin(),bins.end());
        if(peak>0)for(int x=0;x<256;++x)p.drawLine(x,84,x,84-int(80*std::sqrt(bins[x]/peak)));
        p.end();hist->setPixmap(pm);
    };
    auto values=[&]{
        grading_[0]=sl[0]->value()/255.f;
        grading_[1]=std::max(sl[0]->value()+1,sl[1]->value())/255.f;
        for(int i=2;i<12;++i)grading_[i]=sl[i]->value()/100.f;
        grading_[12]=sl[12]->value()/100.f;
        grading_[13]=sl[13]->value()/100.f;
        grading_[14]=sl[14]->value()/100.f;
        grading_[15]=sl[15]->value()/100.f;
        grading_[16]=sl[16]->value()/100.f;
        gradingMasked_=scope->isChecked();
    };
    auto render=[&]{
        QImage out=original;
        for(int y=0;y<out.height();++y)for(int x=0;x<out.width();++x){
            float w=gradingMasked_?mask.constScanLine(y)[x]/255.f:1.f;if(w<=0)continue;
            auto c=original.pixelColor(x,y);float rgb[]={float(c.redF()),float(c.greenF()),float(c.blueF())},z[3];
            for(int k=0;k<3;++k)z[k]=std::pow(std::clamp((rgb[k]-grading_[0])/std::max(0.004f,grading_[1]-grading_[0]),0.f,1.f),1.f/grading_[2]);
            float l=.2126f*z[0]+.7152f*z[1]+.0722f*z[2];
            for(int k=0;k<3;++k){
                z[k]=(z[k]-l)*(1+grading_[5])+l;
                z[k]=(z[k]-.5f)*(1+grading_[4])+.5f+grading_[3]*.25f;
                z[k]+=grading_[7+k]*.2f+grading_[6]*.12f*(1-k)+grading_[10]*.35f*(1-l)*(1-l)+grading_[11]*.35f*l*l;
                z[k]=rgb[k]+w*(std::clamp(z[k],0.f,1.f)-rgb[k]);
            }
            out.setPixelColor(x,y,QColor::fromRgbF(z[0],z[1],z[2],c.alphaF()));
        }
        return out;
    };
    const bool gpu=isValid()&&shader_&&shader_->isLinked();
    auto preview=[&]{values();gradingPreview_=gpu&&!before->isChecked();if(!gpu){composite_=before->isChecked()?original:render();fullTextureDirty_=true;}update();};
    auto applyPreset=[&](int n){
        const int presets[9][12]={
            {0,255,100,0,0,0,0,0,0,0,0,0},
            {3,250,105,0,8,8,0,0,0,0,5,-3},
            {0,255,105,0,18,18,0,0,0,0,40,-25},
            {0,255,105,0,5,10,35,5,0,0,0,0},
            {0,255,100,0,8,5,-35,0,0,5,0,0},
            {5,250,95,0,18,-15,-10,8,0,8,12,-10},
            {0,250,110,5,5,-12,-25,0,0,5,5,0},
            {0,255,110,0,-20,-35,25,8,3,-5,10,-5},
            {0,255,100,0,10,-100,0,0,0,0,0,0}};
        for(int i=0;i<12;++i){QSignalBlocker b(sl[i]);sl[i]->setValue(presets[n][i]);}preview();
    };
    for(auto *s:sl)connect(s,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(preset,&QComboBox::currentIndexChanged,&dialog,[&](int n){applyPreset(n);});
    connect(reset,&QPushButton::clicked,&dialog,[&]{QSignalBlocker b(preset);preset->setCurrentIndex(0);applyPreset(0);});
    connect(scope,&QCheckBox::toggled,&dialog,[&](bool){histogram();preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(autoButton,&QPushButton::clicked,&dialog,[&]{
        double total=0;for(double b:bins)total+=b;if(total<=0)return;
        int lo=0,hi=255;double sum=0;
        while(lo<255&&sum+bins[lo]<total*.005)sum+=bins[lo++];
        sum=0;while(hi>0&&sum+bins[hi]<total*.005)sum+=bins[hi--];
        if(hi-lo<4)return;
        {QSignalBlocker a(sl[0]),b(sl[1]),c(sl[2]);sl[0]->setValue(lo);sl[1]->setValue(hi);sl[2]->setValue(100);}preview();
    });
    hasAiSelection_=false;histogram();preview();
    int decision=dialog.exec();gradingPreview_=false;values();
    composite_=original;hasAiSelection_=selected;fullTextureDirty_=true;
    if(decision==QDialog::Accepted){
        QImage result;
        GpuImageProcessor::GpuImageProcessor::Grade gpuGrade;
        gpuGrade.blackPoint=grading_[0];
        gpuGrade.whitePoint=grading_[1];
        gpuGrade.gamma=grading_[2];
        gpuGrade.brightness=grading_[3];
        gpuGrade.contrast=grading_[4];
        gpuGrade.saturation=grading_[5];
        gpuGrade.temperature=grading_[6];
        gpuGrade.red=grading_[7];
        gpuGrade.green=grading_[8];
        gpuGrade.blue=grading_[9];
        gpuGrade.shadows=grading_[10];
        gpuGrade.highlights=grading_[11];
        gpuGrade.hdrStrength=grading_[12];
        gpuGrade.localContrast=grading_[13];
        gpuGrade.dehaze=grading_[14];
        gpuGrade.clarity=grading_[15];
        gpuGrade.texture=grading_[16];
        QString gpuError;
        bool gpuApplied=false;
        if(context() && isValid()){
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(original,mask,gradingMasked_,
                gpuGrade,&result,&gpuError,2048);
            doneCurrent();
        }else gpuError=tr("OpenGL-контекст недоступен.");
        if(!gpuApplied){
            result=render();
            const float hdr=grading_[12],local=grading_[13];
            const float dehaze=grading_[14],clarity=grading_[15],texture=grading_[16];
            if(hdr!=0.f||local!=0.f||dehaze!=0.f||clarity!=0.f||texture!=0.f){
                for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
                    const float weight=gradingMasked_?mask.constScanLine(y)[x]/255.f:1.f;
                    if(weight<=0.f)continue;
                    const QColor c=result.pixelColor(x,y);
                    const float rgb[3]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                    const float lum=.2126f*rgb[0]+.7152f*rgb[1]+.0722f*rgb[2];
                    float localLum=0.f;
                    const QPoint samples[4]={{(x+1)%result.width(),y},{(x+result.width()-1)%result.width(),y},
                        {x,std::max(0,y-1)},{x,std::min(result.height()-1,y+1)}};
                    for(const QPoint &p:samples){
                        const QColor n=original.pixelColor(p);
                        localLum+=.25f*(.2126f*n.redF()+.7152f*n.greenF()+.0722f*n.blueF());
                    }
                    const float hdrLum=lum/(1.f+std::max(0.f,hdr)*lum*1.5f);
                    const float scale=hdrLum/std::max(.001f,lum);
                    const float detail=lum-localLum;
                    float out[3];
                    for(int k=0;k<3;++k){
                        float target=rgb[k]*(1.f+hdr*(scale-1.f))+hdr*.06f+(lum-localLum)*local*2.f;
                        target+=(rgb[k]-.5f)*dehaze*.55f-detail*dehaze*.35f;
                        target+=detail*clarity*2.2f;
                        target+=(rgb[k]-lum)*texture*.32f+detail*texture*1.4f;
                        out[k]=std::clamp(rgb[k]+weight*(std::clamp(target,0.f,1.f)-rgb[k]),0.f,1.f);
                    }
                    result.setPixelColor(x,y,QColor::fromRgbF(out[0],out[1],out[2],c.alphaF()));
                }
            }
            emit statusMessage(tr("GPU-обработка недоступна — применён CPU-режим: %1").arg(gpuError));
        }else{
            emit statusMessage(tr("Цветокоррекция обработана на GPU тайлами 2048×2048."));
        }
        if(result!=original){pushUndo();editLayer_=result;composite_=result;revision_=nextRevision_++;setModified(revision_!=savedRevision_);clearDiagnostics();}
    }
    update();
}

void SphereView::panoramaAutoCorrection(){
    if(!hasImage()||gradingPreview_||levelPreview_||poleStretchPreview_)return;
    const QImage original=composite_;
    QDialog dialog(this);dialog.setWindowTitle(tr("Автокоррекция панорамы"));
    auto *layout=new QFormLayout(&dialog);
    auto *illumination=new QCheckBox(tr("Автобаланс освещения по секторам сферы"),&dialog);illumination->setChecked(true);
    auto *seam=new QCheckBox(tr("Выравнивание цвета шва 0°/360°"),&dialog);seam->setChecked(true);
    auto *white=new QCheckBox(tr("Автоматический баланс белого"),&dialog);white->setChecked(true);
    auto *strength=new QSlider(Qt::Horizontal,&dialog);strength->setRange(0,100);strength->setValue(70);
    layout->addRow(illumination);layout->addRow(seam);layout->addRow(white);layout->addRow(tr("Сила коррекции"),strength);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const int w=original.width(),h=original.height();
    double sectorSum[16]={},sectorWeight[16]={},rgbSum[3]={},edgeL[3]={},edgeR[3]={};
    const int sx=std::max(1,w/2048),sy=std::max(1,h/512),edgeWidth=std::max(1,w/100);
    for(int y=0;y<h;y+=sy)for(int x=0;x<w;x+=sx){
        auto c=original.pixelColor(x,y);double area=std::sin(PI*(y+0.5)/h);
        int k=std::min(15,x*16/w);double lum=.2126*c.redF()+.7152*c.greenF()+.0722*c.blueF();
        sectorSum[k]+=lum*area;sectorWeight[k]+=area;
        for(int ch=0;ch<3;++ch)rgbSum[ch]+=(ch==0?c.redF():ch==1?c.greenF():c.blueF())*area;
        if(x<edgeWidth||x>=w-edgeWidth)for(int ch=0;ch<3;++ch){
            double v=ch==0?c.redF():ch==1?c.greenF():c.blueF();
            if(x<edgeWidth)edgeL[ch]+=v*area;else edgeR[ch]+=v*area;
        }
    }
    double global=0,totalWeight=0;
    for(int k=0;k<16;++k){global+=sectorSum[k];totalWeight+=sectorWeight[k];}
    global/=std::max(1.0,totalWeight);
    double avg=(rgbSum[0]+rgbSum[1]+rgbSum[2])/3.0;
    float wb[3],seamDelta[3];
    for(int ch=0;ch<3;++ch){
        wb[ch]=float(std::clamp(avg/std::max(.03,rgbSum[ch]/std::max(1.0,totalWeight)),.75,1.33));
        seamDelta[ch]=float(std::clamp((edgeL[ch]-edgeR[ch])/(2.0*std::max(1.0,edgeWidth*double(h)/sy)),-.12,.12));
        panoramaCorrection_[ch]=1;
        panoramaCorrection_[20+ch]=0;
    }
    for(int k=0;k<16;++k){
        double mean=sectorSum[k]/std::max(1.0,sectorWeight[k]);
        panoramaCorrection_[3+k]=float(std::clamp(global/std::max(.04,mean),.75,1.33));
    }
    panoramaCorrection_[19]=.035f;
    auto updateParams=[&]{
        float amount=strength->value()/100.f;
        for(int ch=0;ch<3;++ch){
            panoramaCorrection_[ch]=white->isChecked()?1+(wb[ch]-1)*amount:1;
            panoramaCorrection_[20+ch]=seam->isChecked()?seamDelta[ch]*amount:0;
        }
        for(int k=0;k<16;++k)if(!illumination->isChecked())panoramaCorrection_[3+k]=1;
        else panoramaCorrection_[3+k]=1+(float(std::clamp(global/std::max(.04,sectorSum[k]/std::max(1.0,sectorWeight[k])),.75,1.33))-1)*amount;
        panoramaCorrectionPreview_=!before->isChecked();
        update();
    };
    const bool gpu=isValid()&&shader_&&shader_->isLinked();
    auto preview=[&]{updateParams();if(!gpu)emit statusMessage(tr("GPU-предпросмотр недоступен; используйте CPU-режим."));};
    connect(illumination,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(seam,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(white,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(strength,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    preview();
    int decision=dialog.exec();updateParams();panoramaCorrectionPreview_=false;
    if(decision==QDialog::Accepted){
        QImage result;
        GpuImageProcessor::GpuImageProcessor::Grade grade;
        grade.panoramaAutoCorrection=true;
        grade.whiteBalance[0]=panoramaCorrection_[0];
        grade.whiteBalance[1]=panoramaCorrection_[1];
        grade.whiteBalance[2]=panoramaCorrection_[2];
        for(int k=0;k<16;++k)grade.sectorIllumination[k]=panoramaCorrection_[3+k];
        grade.seamDelta[0]=panoramaCorrection_[20];
        grade.seamDelta[1]=panoramaCorrection_[21];
        grade.seamDelta[2]=panoramaCorrection_[22];
        grade.seamWidth=panoramaCorrection_[19];
        QString gpuError;
        bool gpuApplied=false;
        if(context()&&isValid()){
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(
                original,QImage(),false,grade,&result,&gpuError,2048);
            doneCurrent();
        }else gpuError=tr("OpenGL-контекст недоступен.");
        if(!gpuApplied){
            result=QImage(original.size(),QImage::Format_RGBA8888);
            for(int y=0;y<h;++y)for(int x=0;x<w;++x){
                auto c=original.pixelColor(x,y);float u=(x+.5f)/w,sector=u*16;
                int k=int(sector)%16;float f=sector-k;
                float illum=panoramaCorrection_[3+k]*(1-f)+panoramaCorrection_[3+(k+1)%16]*f;
                float edge=std::max(0.f,1.f-float(std::min(u,1-u))/.035f);
                float rgb[3]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                for(int ch=0;ch<3;++ch)rgb[ch]=std::clamp(rgb[ch]*panoramaCorrection_[ch]*illum+panoramaCorrection_[20+ch]*edge,0.f,1.f);
                result.setPixelColor(x,y,QColor::fromRgbF(rgb[0],rgb[1],rgb[2],c.alphaF()));
            }
            emit statusMessage(tr("Автокоррекция панорамы: CPU-режим (%1)").arg(gpuError));
        }else emit statusMessage(tr("Автокоррекция панорамы обработана на GPU тайлами."));
        if(result!=original){pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;revision_=nextRevision_++;setModified(revision_!=savedRevision_);clearDiagnostics();}
    }
    update();
}

void SphereView::sphericalGradient(){
    if(!hasImage()||gradientPreview_||gradingPreview_||levelPreview_||poleStretchPreview_)return;
    QDialog dialog(this);dialog.setWindowTitle(tr("Сферический градиент"));
    auto *layout=new QFormLayout(&dialog);
    auto *mode=new QComboBox(&dialog);
    mode->addItems({tr("Радиальный от точки на сфере"),tr("По высоте — зенит / надир")});
    layout->addRow(tr("Тип градиента"),mode);
    auto *pick=new QPushButton(tr("Указать центр на сфере"),&dialog);
    auto *centerLabel=new QLabel(tr("Центр: зенит (по умолчанию)"),&dialog);
    layout->addRow(pick);layout->addRow(centerLabel);
    auto *inner=new QSlider(Qt::Horizontal,&dialog);inner->setRange(0,100);inner->setValue(15);
    auto *outer=new QSlider(Qt::Horizontal,&dialog);outer->setRange(1,100);outer->setValue(80);
    auto *strength=new QSlider(Qt::Horizontal,&dialog);strength->setRange(-100,100);strength->setValue(0);
    auto *warmth=new QSlider(Qt::Horizontal,&dialog);warmth->setRange(-100,100);warmth->setValue(0);
    layout->addRow(tr("Радиус начала перехода"),inner);
    layout->addRow(tr("Ширина / радиус окончания"),outer);
    layout->addRow(tr("Осветление / затемнение"),strength);
    layout->addRow(tr("Холодный / тёплый оттенок"),warmth);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const QVector3D oldCenter=gradientCenter_;
    gradientPreview_=true;gradientPicking_=false;
    auto refresh=[&]{
        gradientLatitude_=mode->currentIndex()==1;
        gradientInner_=inner->value()/100.f;
        gradientOuter_=std::max(gradientInner_+.01f,outer->value()/100.f);
        gradientStrength_=strength->value()/100.f;
        gradientWarmth_=warmth->value()/100.f;
        gradientPreview_=!before->isChecked();
        update();
    };
    connect(mode,qOverload<int>(&QComboBox::currentIndexChanged),&dialog,[&](int){refresh();});
    for(auto *slider:{inner,outer,strength,warmth})connect(slider,&QSlider::valueChanged,&dialog,[&](int){refresh();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){refresh();});
    connect(pick,&QPushButton::clicked,&dialog,[&]{
        gradientPicking_=true;centerLabel->setText(tr("Щёлкните по нужной точке на сфере…"));
        dialog.hide();
        emit statusMessage(tr("Выберите центр градиента щелчком по сфере."));
    });
    connect(this,&SphereView::gradientCenterPicked,&dialog,[&]{
        centerLabel->setText(tr("Центр выбран: %1°, %2°")
            .arg(std::atan2(gradientCenter_.x(),-gradientCenter_.z())/rad,0,'f',1)
            .arg(std::asin(clampf(gradientCenter_.y(),-1,1))/rad,0,'f',1));
        dialog.show();
    });
    refresh();
    int decision=dialog.exec();
    gradientPicking_=false;gradientPreview_=false;
    if(decision==QDialog::Accepted){
        const QImage original=composite_;
        QImage result;
        GpuImageProcessor::GpuImageProcessor::Grade grade;
        grade.sphericalGradient=true;
        grade.gradientByLatitude=gradientLatitude_;
        grade.gradientCenterX=gradientCenter_.x();
        grade.gradientCenterY=gradientCenter_.y();
        grade.gradientCenterZ=gradientCenter_.z();
        grade.gradientInner=gradientInner_;
        grade.gradientOuter=gradientOuter_;
        grade.gradientStrength=gradientStrength_;
        grade.gradientWarmth=gradientWarmth_;
        QString gpuError;
        bool gpuApplied=false;
        if(context()&&isValid()){
            makeCurrent();
            gpuApplied=GpuImageProcessor::GpuImageProcessor::applyGrade(
                original,QImage(),false,grade,&result,&gpuError,2048);
            doneCurrent();
        }else gpuError=tr("OpenGL-контекст недоступен.");
        if(!gpuApplied){
            const int w=original.width(),h=original.height();
            result=QImage(original.size(),QImage::Format_RGBA8888);
            for(int y=0;y<h;++y){
                float latitude=(.5f-(y+.5f)/h)*PI;
                for(int x=0;x<w;++x){
                    float longitude=((x+.5f)/w*2-1)*PI;
                    QVector3D d(std::cos(latitude)*std::sin(longitude),std::sin(latitude),-std::cos(latitude)*std::cos(longitude));
                    float coord=gradientLatitude_?(1-d.y())*.5f:std::acos(clampf(QVector3D::dotProduct(d,gradientCenter_),-1,1))/PI;
                    float mask=1.f;
                    if(coord>gradientInner_){
                        float t=clampf((coord-gradientInner_)/std::max(.001f,gradientOuter_-gradientInner_),0,1);
                        mask=1.f-(t*t*(3-2*t));
                    }
                    QColor c=original.pixelColor(x,y);
                    float rgb[3]={float(c.redF()),float(c.greenF()),float(c.blueF())};
                    for(int ch=0;ch<3;++ch){
                        float tint=ch==0?gradientWarmth_*.20f:ch==2?-gradientWarmth_*.20f:0.f;
                        float target=std::clamp(rgb[ch]+tint+(rgb[ch]-.5f)*gradientStrength_,0.f,1.f);
                        rgb[ch]=rgb[ch]+(target-rgb[ch])*mask;
                    }
                    result.setPixelColor(x,y,QColor::fromRgbF(rgb[0],rgb[1],rgb[2],c.alphaF()));
                }
            }
            emit statusMessage(tr("Сферический градиент: CPU-режим (%1)").arg(gpuError));
        }else emit statusMessage(tr("Сферический градиент обработан на GPU тайлами 2048×2048."));
        if(result!=original){pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;revision_=nextRevision_++;setModified(revision_!=savedRevision_);clearDiagnostics();}
    }else gradientCenter_=oldCenter;
    update();
}

void SphereView::architecturalCorrection(){
    if(!hasImage()||architecturePicking_||levelPreview_)return;
    setMode(Mode::Navigate);
    showHorizon();
    architectureGuidePoints_.clear();
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Архитектурная коррекция — вертикали"));
    auto *layout=new QFormLayout(&dialog);
    auto *hint=new QLabel(tr("Выберите две точки на одной вертикальной линии здания. Лучше брать длинное ребро колонны, стены или дверного проёма."),&dialog);
    hint->setWordWrap(true);layout->addRow(hint);
    auto *pick=new QPushButton(tr("Указать вертикальную линию на сфере"),&dialog);
    auto *pointsLabel=new QLabel(tr("Точки не выбраны"),&dialog);
    layout->addRow(pick);layout->addRow(pointsLabel);
    auto *strength=new QSlider(Qt::Horizontal,&dialog);strength->setRange(0,100);strength->setValue(100);
    layout->addRow(tr("Сила коррекции"),strength);
    auto *before=new QCheckBox(tr("Показать оригинал"),&dialog);layout->addRow(before);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addRow(buttons);
    const QImage original=composite_;
    const quint64 doc=documentId_,rev=revision_;
    QQuaternion correction;
    bool hasCorrection=false;
    auto preview=[&]{
        if(!hasCorrection||before->isChecked()){levelPreview_=false;update();return;}
        levelRotation_=QQuaternion::slerp(QQuaternion(),correction,strength->value()/100.f);
        levelPreview_=true;update();
    };
    connect(pick,&QPushButton::clicked,&dialog,[&]{
        architectureGuidePoints_.clear();architecturePicking_=true;
        pointsLabel->setText(tr("Щёлкните первую, затем вторую точку одной вертикали."));
        dialog.hide();
        emit statusMessage(tr("Выберите две точки на одной вертикали здания."));
    });
    connect(this,&SphereView::architectureGuidePointPicked,&dialog,[&]{
        if(architectureGuidePoints_.size()<2)return;
        const QVector3D a=architectureGuidePoints_[0],b=architectureGuidePoints_[1];
        QVector3D normal=QVector3D::crossProduct(a,b);
        const float separation=std::acos(clampf(QVector3D::dotProduct(a,b),-1.f,1.f));
        if(normal.length()<0.02f||separation<3.f*rad||separation>150.f*rad){
            architectureGuidePoints_.clear();
            pointsLabel->setText(tr("Точки слишком близко или почти противоположны. Выберите заново."));
            dialog.show();return;
        }
        normal.normalize();
        QVector3D horizontal(normal.x(),0.f,normal.z());
        if(horizontal.length()<0.02f){
            pointsLabel->setText(tr("Эта линия уже близка к вертикальной. Можно выбрать другую."));
            architectureGuidePoints_.clear();dialog.show();return;
        }
        horizontal.normalize();
        correction=QQuaternion::rotationTo(horizontal,normal);
        hasCorrection=true;
        pointsLabel->setText(tr("Вертикаль определена. Можно менять силу коррекции."));
        dialog.show();preview();
    });
    connect(strength,&QSlider::valueChanged,&dialog,[&](int){preview();});
    connect(before,&QCheckBox::toggled,&dialog,[&](bool){preview();});
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const int decision=dialog.exec();
    architecturePicking_=false;levelPreview_=false;
    if(doc==documentId_&&rev==revision_&&decision==QDialog::Accepted&&hasCorrection&&strength->value()>0){
        const QQuaternion applied=QQuaternion::slerp(QQuaternion(),correction,strength->value()/100.f);
        QImage result(original.size(),QImage::Format_RGBA8888);
        if(!result.isNull()){
            for(int y=0;y<result.height();++y)for(int x=0;x<result.width();++x){
                const QVector3D direction=SphericalRaster::pixelDirection(x,y,result.width(),result.height());
                result.setPixelColor(x,y,QColor::fromRgba(SphericalRaster::sampleDirection(original,applied.rotatedVector(direction))));
            }
            if(result!=original){
                pushUndo();editLayer_=result;composite_=result;fullTextureDirty_=true;
                revision_=nextRevision_++;setModified(revision_!=savedRevision_);
                clearAiSelection();clearDiagnostics();resetMesh();resetLine();
                emit statusMessage(tr("Архитектурная вертикаль выровнена. Ctrl+Z — отменить."));
            }
        }
    }
    architectureGuidePoints_.clear();update();
}
