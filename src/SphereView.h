#pragma once
#include <QOpenGLWidget>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLBuffer>
#include <QOpenGLVertexArrayObject>
#include <QImage>
#include <QColor>
#include <QPointF>
#include <QVector3D>
#include <QVector2D>
#include <QQuaternion>
#include <QRegion>
#include "SphericalRaster.h"
#include "SphericalAI.h"
#include <memory>
#include <optional>

class QEnterEvent;

class SphereView final : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core {
    Q_OBJECT
public:
    enum class Mode { Navigate, Brush, Eraser, CloneStamp, Smudge, Push, Bloat, Pinch, SphericalWarp, SphericalStretch, SphericalCompress,
                      AiSharpen, AiInpaint, RoundObject, MeshWarp, Straighten, SmartSelect, ObjectSelect };
    explicit SphereView(QWidget *parent = nullptr);
    ~SphereView() override;
    bool openImage(const QString &path, QString *error = nullptr);
    bool saveImage(const QString &path);
    bool hasImage() const { return !baseImage_.isNull(); }
    void setMode(Mode mode);
    void setBrushColor(const QColor &color) { brushColor_ = color; }
    void setBrushRadius(double degrees);
    void setToolStrength(double value) { toolStrength_ = qBound(0.0, value, 1.0); update(); }
    void undo();
    void redo();
    void setBaseLayerVisible(bool visible);
    void setEditLayerVisible(bool visible);
    void setEditLayerOpacity(int percent);
    void createLayer();
    void mergeLayers();
    bool addImageLayer(const QString &path);
    void selectExtraLayer(int index);
    void moveSelectedLayer(int dxPixels, int dyPixels);
    void mirrorSelectedLayer(bool horizontal);
    void duplicateSelectedLayer();
    void setSelectedLayerOpacity(int percent);
    void removeSelectedLayer();
    void restoreSelectedObject();
    void featherObjectSelection(int radiusPixels);
    void applySelectionAsLayerMask();
    void setSelectedLayerMaskEnabled(bool enabled);
    void moveSelectionToNewLayer();
    void mergeSelectedLayerDown();
    void resetSelectedLayerTransform();
    void setLayerTransformMode(bool enabled);
    void extractSelectionToLayer();
    void clearObjectSelection();
    void setObjectTransform(float scale, float rotationDegrees, bool flipH, bool flipV);
    bool hasObjectSelection() const { return !objectSelection_.isNull(); }
    int extraLayerCount() const { return extraLayers_.size(); }
    QStringList extraLayerNames() const;
    Mode mode() const { return mode_; }
    quint64 documentId() const { return documentId_; }
    std::optional<SphericalAI::Patch> prepareAiPatch() const;
    bool applyAiResult(const SphericalAI::Patch &patch, const QImage &result);
    void clearAiSelection();
    void smoothSeam();
    void smartSeam();
    void previewSeam();
    void selectSeamForAi();
    void showSeam();
    void diagnosePanorama();
    void autoLevelHorizon();
    void manualLevelHorizon();
    void stretchPoleTexture(bool cylindrical = false);
    void convertProjection();
    void localColorCorrection();
    void colorGrading();
    void panoramaAutoCorrection();
    void sphericalGradient();
    void clearDiagnostics();
    void roundObject();
    void roundFromSelection();
    void applyMesh();
    void resetMesh();
    void straightenLine();
    void architecturalCorrection();
    void resetLine();
    void showZenith();
    void showNadir();
    void showHorizon();
    void repairPole();
    bool prepareObjectRemoval();
    void smartSelect(const QVector3D &center, int operation);
    quint64 selectionRequest_=0;
    bool isModified() const { return modified_; }

signals:
    void imageChanged();
    void modifiedChanged(bool modified);
    void statusMessage(const QString &message);
    void gradientCenterPicked();
    void architectureGuidePointPicked();

protected:
    void initializeGL() override;
    void resizeGL(int width, int height) override;
    void paintGL() override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;

private:
    void uploadTexture();
    void uploadMaskTexture();
    QVector3D directionFromScreen(const QPointF &pos) const;
    void paintAt(const QVector3D &direction);
    void strokeBetween(const QVector3D &a, const QVector3D &b);
    void pushUndo();
    void setModified(bool modified);
    void refreshComposite();
    std::optional<QVector3D> roundCenter_;
    QVector<QVector3D> roundContour_;
    QVector<QVector3D> linePoints_;
    std::optional<QVector3D> meshCenter_;
    QVector3D meshU_, meshV_;
    float meshExtent_ = 0.2f;
    QVector<QVector2D> meshOffsets_;
    int meshDrag_ = -1;
    bool meshDragging_ = false;
    QVector2D meshStart_;
    struct DiagnosticMark { QVector3D direction; QColor color; QString label; };
    QVector<DiagnosticMark> diagnosticMarks_;
    quint64 diagnosticDocument_=0, diagnosticRevision_=0;
    QImage baseImage_;
    QImage editLayer_;
    QImage composite_;
    QImage cloneSnapshot_;
    QImage aiMask_;
    QRegion aiMaskDirty_;
    bool fullMaskDirty_ = true;
    bool hasAiSelection_ = false;
    std::unique_ptr<QOpenGLShaderProgram> shader_;
    QOpenGLBuffer vertexBuffer_{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer indexBuffer_{QOpenGLBuffer::IndexBuffer};
    QOpenGLVertexArrayObject vertexArray_;
    GLuint texture_ = 0;
    GLuint maskTexture_ = 0;
    GLsizei indexCount_ = 0;
    bool poleStretchPreview_=false;
    float poleStretch_=0;
    bool poleCylinder_=false;
    bool poleOpening_=true;
    bool projectionPreview_=false, projectionFill_=false;
    int projectionType_=0;
    float projectionTop_=60.f, projectionBottom_=60.f, projectionHorizon_=0.5f, projectionCurve_=1.f;
    float poleCylinderExtent_=0.5f;
    bool levelPreview_=false;
    bool levelDragging_=false;
    QVector3D levelAnchor_;
    Q_SIGNAL void levelRotationChanged();
    QQuaternion levelRotation_;
    bool architecturePicking_=false;
    QVector<QVector3D> architectureGuidePoints_;
    bool gradientPreview_=false, gradientPicking_=false;
    bool gradientLatitude_=false;
    QVector3D gradientCenter_{0,1,0};
    float gradientInner_=0.15f, gradientOuter_=0.8f, gradientStrength_=0.0f, gradientWarmth_=0.0f;
    bool panoramaCorrectionPreview_=false;
    float panoramaCorrection_[28]={};
    bool gradingPreview_=false, gradingMasked_=false;
    float grading_[17]={};
    bool colorPreview_=false;
    float colorValues_[6]={};
    bool fullTextureDirty_ = true;
    QRegion partialTextureDirty_;
    Mode mode_ = Mode::Navigate;
    QColor brushColor_{Qt::red};
    double brushRadius_ = 2.0;
    double toolStrength_ = 0.5;
    int poleView_ = 0;
    float savedPitch_ = 0, savedFov_ = 75;
    void showPole(int pole);
    float yaw_ = 0.0f;
    float pitch_ = 0.0f;
    float fov_ = 75.0f;
    QVector3D cursorDirection_{0, 0, -1};
    bool cursorInside_ = false;
    QPoint lastMouse_;
    bool dragging_ = false;
    bool painting_ = false;
    bool sphericalWarpDragging_ = false;
    QVector3D sphericalWarpStart_;
    QVector3D sphericalWarpEnd_;
    std::optional<QVector3D> lastStroke_;
    std::optional<QVector3D> cloneSource_;
    QQuaternion cloneRotation_;
    struct ExtraLayer { QString name; QImage image; QImage originalImage; QImage mask; bool maskEnabled=true; bool visible=true; int opacity=100; int offsetX=0,offsetY=0; float scale=1.f,rotation=0.f; bool flipH=false,flipV=false; };
    struct EditState {
        QImage layer, base;
        QVector<ExtraLayer> extraLayers;
        QImage selection;
        int selectedLayer=-1;
        quint64 revision = 0;
    };
    QVector<EditState> undoStack_;
    QVector<EditState> redoStack_;
    quint64 revision_ = 0;
    quint64 savedRevision_ = 0;
    quint64 nextRevision_ = 1;
    quint64 documentId_ = 0;
    bool strokeHasChanged_ = false;
    bool modified_ = false;
    QVector<ExtraLayer> extraLayers_;
    int selectedExtraLayer_=-1;
    bool baseLayerVisible_ = true, editLayerVisible_ = true;
    int editLayerOpacity_ = 100;
    QImage objectSelection_;
    bool objectSelecting_=false, objectDragging_=false;
    QPointF objectLastUv_;
    float objectScale_=1.f, objectRotation_=0.f;
    bool objectFlipH_=false, objectFlipV_=false;
    int transformHandle_=-1;
    QPointF transformStartUv_;
    QRectF transformStartBounds_;
    QPolygonF transformStartQuad_;
    QPolygonF selectedLayerQuad_;
    bool layerTransformDragging_=false;
    int layerTransformHandle_=-1;
    QPointF layerTransformStartUv_;
    QRectF layerTransformStartRect_;
    static constexpr int historyLimit_ = 12;
};
