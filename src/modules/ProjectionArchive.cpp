#include "StationReceiver.h"
#include "acquisition/CaptureOutput.h"
#include "acquisition/DetectorImage.h"
#include "acquisition/ScanRecipeTypes.h"
#include "processing/recon/ReconProjectionSource.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUuid>
#include <QThread>
#include <cmath>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <QScopeGuard>
#endif

namespace ct::station {
namespace {
using Json = QJsonObject;
QByteArray encode(const Json &o) { return QJsonDocument(o).toJson(QJsonDocument::Compact)+'\n'; }
QString sha(const QByteArray &b) {
    return QString::fromLatin1(QCryptographicHash::hash(b,QCryptographicHash::Sha256).toHex());
}
void require(bool ok, const char *reason) {
    if (!ok) throw QString::fromLatin1(reason);
}
QByteArray read(const QString &file, qint64 limit = 64*1024*1024) {
#ifdef Q_OS_WIN
    // A reader on a Windows share must not block QSaveFile replacing the
    // producer's live manifest. Read a single immutable file handle.
    if (file.endsWith("/manifest.json") || file.endsWith("/station.json")) {
        const auto path=QDir::toNativeSeparators(file);
        HANDLE h=CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),GENERIC_READ,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        require(h!=INVALID_HANDLE_VALUE,"Manifest unavailable");
        const auto close=qScopeGuard([h] { CloseHandle(h); });
        LARGE_INTEGER size{};
        require(GetFileSizeEx(h,&size) && size.QuadPart>0 && size.QuadPart<=limit,"Invalid manifest size");
        QByteArray data(size.QuadPart,Qt::Uninitialized);
        DWORD count=0;
        require(ReadFile(h,data.data(),DWORD(data.size()),&count,nullptr) && count==data.size(),"Short manifest read");
        return data;
    }
#endif
    QFile f(file);
    require(!QFileInfo(file).isSymLink() && f.open(QIODevice::ReadOnly) &&
            f.size()>0 && f.size()<=limit,"Missing or invalid input");
    auto bytes=f.readAll();
    require(bytes.size()==f.size() && f.error()==QFileDevice::NoError,"Incomplete read");
    return bytes;
}
Json parse(const QByteArray &b) {
    const auto o=QJsonDocument::fromJson(b).object();
    require(!o.isEmpty(),"Invalid JSON");
    return o;
}
void immutable(const QString &file, const QByteArray &bytes) {
    if (QFileInfo::exists(file)) {
        require(read(file)==bytes,"Immutable metadata conflict");
        return;
    }
    QSaveFile f(file);
    require(f.open(QIODevice::WriteOnly) && f.write(bytes)==bytes.size() && f.commit(),"Metadata commit failed");
}
QString number(int n) {return QString::number(n).rightJustified(6,'0');}
QString digest(const QString &path) {
    QFile f(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    require(!QFileInfo(path).isSymLink() && f.open(QIODevice::ReadOnly) && hash.addData(&f)
            && f.error()==QFileDevice::NoError,"Cannot verify archive");
    return QString::fromLatin1(hash.result().toHex());
}
void folder(const QString &path) {
    require(!QFileInfo(path).isSymLink() && QDir().mkpath(path),"Cannot create archive directory");
}
QString writeTiff(const QString &file,const QByteArray &pixels,int w,int h,int bits,double px,double py) {
    // Compare an orphan from a crash against freshly encoded pixels, never
    // trust a matching filename as proof of an acknowledged image.
    const bool existing=QFileInfo::exists(file);
    const QString tmp=existing ? file+".verify-"+QUuid::createUuid().toString(QUuid::Id128)+".tif" : file;
    QString error;
    require(acq::saveCaptureImage(tmp,pixels,w,h,bits,error,px,py),"TIFF write or pixel verification failed");
    const auto sum=digest(tmp);
    if (existing) {
        QFile::remove(tmp);
        require(digest(file)==sum,"Orphan TIFF conflict");
    }
    return sum;
}
}

QJsonObject readStationJson(const QString &file) {
    try { return parse(read(file,1024*1024)); }
    catch (const QString &) { return {}; }
}

QJsonObject readProgress(const QString &root) {
    try {
        if (root.isEmpty() || !QDir::isAbsolutePath(root)) return {};
        const auto data=parse(read(QDir(root).filePath("station.json"),1024*1024));
        if (data["schemaVersion"].toInt()!=1 || !data["jobs"].isArray() ||
            data["jobs"].toArray().size()>32 || !data["heartbeat"].isString()) return {};
        return data;
    } catch (...) { return {}; }
}

bool saveJson(const QString &file,const Json &data) {
    const auto b=encode(data);
    // A transient Windows reader may hold the previous status file without delete sharing.
    for (int attempt=0;attempt<4;++attempt) {
        QSaveFile out(file);
        if (!out.open(QIODevice::WriteOnly) || out.write(b)!=b.size()) return false;
        if (out.commit()) return true;
        if (attempt<3) QThread::msleep(15);
    }
    return false;
}

struct ProjectionArchive::State {
    Transfer result;
    QString id, source, log, headerSha;
    Json recipe, geo, profile, corrections, snapshots, applied;
    QJsonArray map;
    int n=0, group=0, width=0, height=0, bits=0, consumed=0, chunk=0, direction=0;
    double pitchX=0,pitchY=0,tx=0,sz=0,dz=0,span=0,start=0;
    int sign=1;
    bool helix=false, offset=false;
    std::unique_ptr<QLockFile> lock;
    QJsonArray accepted, poses;
    std::vector<quint64> sums;
    QByteArray logBytes;

    void initialize(const Json &manifest,const QString &root,const Json &profiles) {
        id=manifest["runId"].toString();
        require(QRegularExpression("^run-[0-9]+-[0-9]+$").match(id).hasMatch() &&
                QFileInfo(source).fileName()==id && manifest["scanKind"]=="AreaStepCT","Expected a step CT run");
        result.directory=QDir(root).filePath(id);
        folder(result.directory);
        const auto base=result.directory+"/";
        lock=std::make_unique<QLockFile>(base+".receive.lock");
        lock->setStaleLockTime(0);
        require(lock->tryLock(0),"Another receiver owns this run");
        for (auto sub : {"Projections","Frames","Capture"}) folder(base+sub);
        for (QString key : {"recipe","geometry","calibration","devices"}) {
            const auto bytes=read(source+"/"+key+".json");
            const auto hash=sha(bytes);
            require(hash==manifest[key+"Sha256"].toString(),"Frozen metadata checksum mismatch");
            immutable(base+"Capture/"+key+".json",bytes);
            snapshots.insert(key+"Sha256",hash);
            if (key=="recipe") recipe=parse(bytes);
            if (key=="geometry") geo=parse(bytes);
        }
        n=recipe["projectionCount"].toInt();
        group=recipe["framesPerProjection"].toInt();
        span=recipe["scanSpanDeg"].toDouble();
        start=recipe["startAngleDeg"].toDouble();
        direction=recipe["rotationDirection"].toInt();
        const auto pattern=recipe["scanPattern"].toString();
        helix=pattern=="Helical";
        offset=pattern=="TxOffset";
        require((helix || offset || pattern=="StandardCircular") && recipe["kind"]=="AreaStepCT" &&
                n>0 && n<=36000 && group>0 && group<=1024 && span>0 && span/n<180 &&
                (direction==1 || direction==-1) && recipe["explicitAnglesDeg"].toArray().isEmpty(),
                "Unsupported trajectory");
        require(geo["sodMm"].toDouble()>0 && geo["sddMm"].toDouble()>geo["sodMm"].toDouble() &&
                span>=1 && n*360.0/span<=100000,"Invalid scan geometry");
        result.planned=n;
        applied=geo["appliedCorrections"].toObject();
        const auto mode=QString::number(recipe["detectorModeId"].toInt(-1));
        profile=profiles.value(recipe["pair"].toString()+"/"+mode).toObject();
        log=base+"projections.committed.jsonl";
        if (QFileInfo::exists(log)) resume();
        require(!QFileInfo::exists(result.directory+"/session_final.json") || result.committed>0,
                "Sealed session lost its index");
    }

    void resume() {
        QFile f(log);
        require(!QFileInfo(log).isSymLink() && f.open(QIODevice::ReadWrite),"Cannot open archive log");
        while(!f.atEnd()) {
            const auto line=f.readLine();
            require(f.error()==QFileDevice::NoError,"Archive read failure");
            if (!line.endsWith('\n')) {
                require(!QFileInfo::exists(result.directory+"/session_final.json") &&
                        f.resize(logBytes.size()),"Damaged sealed log");
                break;
            }
            auto row=parse(line);
            const auto sum=row.take("receiptSha256").toString();
            require(sum==sha(encode(row)),"Damaged projection receipt");
            const int i=result.committed+1;
            const auto name="Projections/Proj_"+number(i)+".tif";
            require(row["runId"]==id && row["projectionIndex"].toInt()==i && i<=n &&
                    row["relativePath"]==name && row["sha256"]==digest(result.directory+"/"+name),
                    "Committed TIFF conflict");
            const auto frames=row["sourceFrames"].toArray();
            require(row["inputChunks"].isArray() && !row["inputChunks"].toArray().isEmpty(),"Missing chunk references");
            require(frames.size()==group,"Invalid frame range");
            for (const auto &v : frames) {
                const auto frame=v.toObject();
                require(frame["sequence"].toInteger()==++consumed,"Invalid source frame sequence");
                if (group>1) require(frame["sha256"]==digest(result.directory+"/Frames/Frame_"+number(consumed)+".tif"),
                                     "Source frame conflict");
                if (consumed==1) begin(frame);
            }
            const auto chunks=row["inputChunks"].toArray();
            for (auto item : chunks) accepted.append(item);
            chunk=accepted.size();
            result.committed=i;
            logBytes+=line;
        }
    }

    void begin(const Json &row) {
        map=row["detectorMap"].toArray();
        require(map.size()==9,"Missing detector mapping");
        acq::DetectorImageMap m{map[0].toInt(),map[1].toInt(),map[2].toInt(),map[3].toBool(),
            map[4].toBool(),map[5].toInt(),map[6].toInt(),map[7].toInt(),map[8].toInt()};
        require(m.valid(),"Invalid detector mapping");
        width=m.w; height=m.h; bits=row["validBits"].toInt();
        require(bits>0 && bits<=16 && qint64(width)*height<=64*1024*1024,"Invalid frame geometry");
        pitchX=geo["pixelPitchHorizMm"].toDouble();
        pitchY=geo["pixelPitchVertMm"].toDouble();
        const auto bin=geo["bin"].toArray();
        require(pitchX>0 && pitchY>0 && bin.size()==2 && bin[0].toInt()>0 && bin[1].toInt()>0,
                "Missing pixel calibration");
        sz=row["actualSzMm"].toDouble(); dz=row["actualDzMm"].toDouble(); tx=row["actualTxMm"].toDouble();
        const double center=acq::AreaTrajectory::txCenterMm;
        const auto params=recipe["areaTrajectory"].toObject();
        const double lift=params["pitchMm"].toDouble();
        corrections=row["corrections"].toObject();
        const auto mode=QString::number(recipe["detectorModeId"].toInt());
        const int zSign=profile["szToObjectZSign"].toInt();
        const auto rotation=profile["positiveTr"].toString();
        sign=rotation=="CCW" ? -1 : 1;
        const auto air=profile["effectiveAirI0"].toDouble();
        const auto version=profile["version"].toString();
        result.calibrated=air>0 && !version.isEmpty() && (rotation=="CW" || rotation=="CCW") &&
            (!helix || (zSign==1 || zSign==-1)) &&
            applied["offsetApplied"].toBool() && applied["gainApplied"].toBool() &&
            corrections["hardwareOffset"].toBool() && corrections["hardwareGain"].toBool() &&
            std::abs(tx-center-(offset ? params["txOffsetMm"].toDouble() : 0.0))<=0.05 &&
            (!helix || (lift!=0 && span>=360)) && m.turns==0;
        Json detector{{"model","Varex4343HE"},{"modeId",mode},{"binX",bin[0]},{"binY",bin[1]},
            {"rawWidth",m.rawW},{"rawHeight",m.rawH},{"pixelWidthMm",pitchX},{"pixelHeightMm",pitchY},
            {"configuredFrameRateHz",recipe["rateHz"]},{"clockwiseDegrees",m.turns*90},
            {"flipX",m.flipX},{"flipY",m.flipY},{"roi",QJsonArray{m.x,m.y,m.w,m.h}},
            {"opticalPrincipalPointRawPx",QJsonArray{(m.rawW-1)*0.5,(m.rawH-1)*0.5}},
            {"principalPointOutputPx",QJsonArray{(m.fullW()-1)*0.5-m.x,(m.fullH()-1)*0.5-m.y}},
            {"corInitMode","PendingAuto"},{"detectorTiltDeg",geo["detectorTiltDeg"]}};
        Json tr{{"plannedProjectionCount",n},{"projsPerTurn",qRound(n*360.0/span)},
            {"plannedStartAngleDeg",start*sign},{"plannedAngularSpanDeg",span*direction*sign},
            {"rotationDir",direction*sign>0 ? "CW":"CCW"},{"angleZeroRef","TR_Home_0deg"}};
        if (helix) tr.insert("helical",Json{{"enabled",true},{"plannedPitchMmPerTurn",std::abs(lift)},
            {"plannedTurns",span/360.0},{"helicalDir",lift*zSign>0?"Upward":"Downward"},
            {"zReferenceConvention","FirstFrame"},{"szOriginMm",sz},{"dzOriginMm",dz},{"szToObjectZSign",zSign}});
        Json txInfo{{"txActualMm",tx},{"txCenterMm",center},{"txMechanicalOffsetMm",tx-center},
            {"txSignToDetectorU",1},{"txSignAppliedInOutputCoords",true},
            {"txPoseSource","Measured"},{"txPoseTrusted",true}};
        Json geometry{{"sodMm",geo["sodMm"]},{"sddMm",geo["sddMm"]},{"detector",detector},
            {"geomCalibVersion",geo["version"]},{"tx",txInfo}};
        Json intensity{{"domain","CorrectedCounts"},{"pixelType","UInt16"},{"storageContainer","tiff"},
            {"endianness","Little"},{"validBits",bits},{"appliedCorrections",applied},
            {"calibrationScale",Json{{"effectiveAirI0",result.calibrated?air:0.0},
                {"zeroOffset",profile["zeroOffset"].toDouble()},{"scaleSource","StationProfile"},{"scaleVersion",version}}}};
        Json header{{"schema","ctstudio-recon-session/v1"},{"schemaVersion",1},{"runId",id},
            {"scanKind",helix?"HelicalCBCT":offset?"TxOffsetCBCT":"CircularCBCT"},
            {"plannedTrajectory",tr},{"geometry",geometry},{"intensity",intensity},
            {"validationPolicy",Json{{"txDriftToleranceMm",0.05},{"szDzSyncToleranceMm",0.1},{"angleDeviationToleranceDeg",0.5}}},
            {"captureSnapshots",snapshots},{"stationCalibrated",result.calibrated},
            {"recipeBinding",Json{{"scanRecipeId",recipe["recipeId"]},{"reconRecipeId",profile["recipeId"]},
                {"reconRecipeVersion",profile["recipeVersion"]}}}};
        if (recipe.contains("stationRecipe")) {
            const auto binding=recipe["stationRecipe"].toObject();
            require(binding["sourceRunId"]==id && binding["scanRecipeId"]==recipe["recipeId"],
                    "Invalid station recipe binding");
            header["recipeBinding"]=Json{{"scanRecipeId",binding["scanRecipeId"]},
                {"reconRecipeId",binding["reconRecipeId"]},
                {"reconRecipeVersion",binding["baseReconRecipeVersion"]}};
            header["stationRecipe"]=binding;
        }
        const auto bytes=encode(header);
        immutable(result.directory+"/scan_session.json",bytes);
        headerSha=sha(bytes);
        if (m.turns%2) std::swap(pitchX,pitchY);
    }


    void frame(Json row,QByteArray pixels) {
        const int seq=consumed+1;
        require(row["sequence"].toInteger()==seq && row["kind"]=="ImageFrame" && row["valid"].toBool() &&
                row["trustedAssociation"].toBool() && row["settledEncoder"].toBool(),"Invalid step frame");
        for (auto key : {"actualAngleDeg","actualSzMm","actualDzMm","actualTxMm"})
            require(row[key].isDouble(),"Missing measured position");
        if (seq==1) begin(row);
        require(corrections==row["corrections"].toObject() && map==row["detectorMap"].toArray() && row["width"].toInt()==width &&
                row["height"].toInt()==height && row["validBits"].toInt()==bits &&
                pixels.size()==qint64(width)*height*2,"Detector changed mid-run");
        const auto target=start+direction*span*result.committed/n;
        const auto error=std::remainder(row["actualAngleDeg"].toDouble()-target,360.0);
        const auto z=helix ? recipe["areaTrajectory"].toObject()["pitchMm"].toDouble()*
                     span/360.0*result.committed/n : 0.0;
        require(std::abs(error)<=0.5 && std::abs(row["actualTxMm"].toDouble()-tx)<=0.05 &&
                std::abs(row["actualDzMm"].toDouble()-dz-z)<=0.1 &&
                std::abs(row["actualSzMm"].toDouble()-sz-z)<=0.1,"Position deviation");
        if (!poses.isEmpty()) {
            const auto first=poses.first().toObject();
            require(first["epoch"]==row["epoch"] &&
                    std::abs(std::remainder(first["actualAngleDeg"].toDouble()-row["actualAngleDeg"].toDouble(),360.0))
                        <=0.001,"Mixed projection group");
        }
        if (group>1) {
            if (sums.empty()) sums.resize(size_t(width)*height);
            auto *p=reinterpret_cast<quint16 *>(pixels.data());
            for (size_t i=0;i<sums.size();++i) sums[i]+=p[i];
            row.insert("sha256",writeTiff(result.directory+"/Frames/Frame_"+number(seq)+".tif",
                                           pixels,width,height,bits,pitchX,pitchY));
            if (seq%group==0) {
                for (size_t i=0;i<sums.size();++i) p[i]=quint16((sums[i]+group/2)/group);
                sums.clear();
            }
        }
        poses.append(row);
        consumed=seq;
        if (seq%group) return;
        const int view=result.committed+1;
        const auto name="Projections/Proj_"+number(view)+".tif";
        const auto path=result.directory+"/"+name;
        const auto hash=writeTiff(path,pixels,width,height,bits,pitchX,pitchY);
        Json record{{"schemaVersion",1},{"runId",id},{"projectionIndex",view},
            {"sourceFrameRange",QJsonArray{seq-group+1,seq}},{"averagedFrames",group},
            {"aggregationVersion",group==1?"single-raw-v1":"mean-u16-v1"},{"relativePath",name},
            {"pixelFormat","UInt16"},{"storageContainer","tiff"},{"width",width},{"height",height},
            {"byteLength",QFileInfo(path).size()},{"sha256",hash},{"appliedCorrections",applied},
            {"cumulativeAngleDeg",sign*(target+error)},{"szMm",row["actualSzMm"]},
            {"dzMm",row["actualDzMm"]},{"txMm",row["actualTxMm"]},{"poseSource","Measured"},
            {"poseTrusted",true},{"timeSource","StepSettledEncoder"},{"sourceFrames",poses},
            {"inputChunks",pending}};
        record.insert("receiptSha256",sha(encode(record)));
        const auto line=encode(record);
        QFile f(log);
        require(f.open(QIODevice::WriteOnly|QIODevice::Append) && f.size()==logBytes.size() &&
                f.write(line)==line.size() && f.flush(),"Projection log commit failed");
        logBytes+=line;
        result.committed=view;
        poses={}; pending={};
    }
    QJsonArray pending;

    void process(const QString &from,const QString &root,const Json &profiles,const std::atomic_bool *cancel) {
        const auto bytes=read(from+"/manifest.json");
        const auto m=parse(bytes);
        if (id.isEmpty()) {
            if (m["scanKind"]!="AreaStepCT" && m["scanKind"].isString()) {
                result.sealed=true;
                return;
            }
            source=from;
            initialize(m,root,profiles);
        }
        require(source==from && m["runId"]==id && m["formatVersion"].toInt()==1 &&
                m["plannedSamples"].toInteger()==qint64(n)*group,"Manifest identity conflict");
        for(auto it=snapshots.begin();it!=snapshots.end();++it)
            require(m[it.key()]==it.value(),"Capture configuration changed");
        result.live=m["state"]=="Running";
        const auto chunks=m["committedChunks"].toArray();
        require(chunks.size()>=chunk && chunks.size()<=n*group,"Chunk watermark conflict");
        for (int i=0;i<chunk;++i) require(chunks.at(i)==accepted.at(i),"Committed chunk changed");
        const int initial=result.committed;
        while(chunk<chunks.size()) {
            if (cancel && result.committed-initial>=8) return;
            if (cancel && cancel->load()) return;
            auto c=chunks.at(chunk).toObject();
            const int index=chunk+1;
            const QString num=number(index);
            require(c["index"].toInt()==index && c["samples"].toInt()>0 &&
                    c["samples"].toInt()<=group-(consumed%group) && consumed<n*group,
                    "Invalid chunk boundary");
            const auto idx=read(source+"/index/samples-"+num+".jsonl",8*1024*1024);
            require(sha(idx)==c["indexSha256"].toString() && idx.endsWith('\n'),"Index checksum mismatch");
            auto lines=idx.split('\n');
            lines.removeLast();
            require(lines.size()==c["samples"].toInt(),"Index count mismatch");
            const auto data=read(source+"/data/chunk-"+num+".bin",160*1024*1024);
            require(data.size()==c["bytes"].toInteger() && sha(data)==c["sha256"].toString(),
                    "Chunk checksum mismatch");
            pending.append(c);
            qint64 offsetBytes=0;
            for (const auto &line : lines) {
                const auto row=parse(line);
                const auto length=row["byteLength"].toInteger();
                require(row["chunkIndex"].toInt()==index && row["byteOffset"].toInteger(-1)==offsetBytes &&
                        length>0 && length<=data.size()-offsetBytes,"Invalid frame range");
                frame(row,data.mid(offsetBytes,length));
                offsetBytes+=length;
            }
            require(offsetBytes==data.size(),"Chunk length mismatch");
            accepted.append(c);
            ++chunk;
        }
        const auto state=m["state"].toString();
        if (state!="Completed" && state!="Aborted" && state!="Failed" && state!="Interrupted") return;
        const bool complete=state=="Completed";
        require(!complete || (result.committed==n && consumed==n*group),"Missing projections");
        if (!result.committed) {
            result.sealed=true;
            return;
        }
        require(digest(log)==sha(logBytes) && digest(result.directory+"/scan_session.json")==headerSha,
                "Archive log changed");
        recon::CommittedStreamProjectionSource reader;
        QString error;
        recon::ProjectionSourceWatermark watermark;
        require(reader.open(result.directory,&error) && reader.refresh(&watermark,&error) &&
                watermark.committedContiguousCount==result.committed && !watermark.hasConflict,
                "Reconstruction reader rejected the archive");
        const auto verified=reader.verifyFinalManifestIntegrity(false);
        require(verified.computedCanonicalIndexSha256.size()==64,"Cannot seal projection log");
        QJsonArray missing;
        for (int index : watermark.missingIndices) missing.append(index);
        const Json final{{"schema","ctstudio-recon-session-final/v1"},{"schemaVersion",1},{"runId",id},
            {"status",state},{"scanSessionSha256",headerSha},{"committedLogSha256",verified.computedCanonicalIndexSha256},{"logFileSha256",sha(logBytes)},
            {"plannedProjectionCount",n},{"committedUniqueCount",result.committed},
            {"missingIndices",missing},{"untrustedPoseCount",0},
            {"publishable",complete && result.calibrated}};
        immutable(result.directory+"/Capture/manifest.json",bytes);
        immutable(result.directory+"/session_final.json",encode(final));
        const auto check=reader.verifyFinalManifestIntegrity(true);
        require(check.ok && (!complete || !result.calibrated || check.publishable),"Archive verification failed");
        result.complete=complete;
        result.sealed=true;
    }
};

ProjectionArchive::ProjectionArchive()=default;
ProjectionArchive::~ProjectionArchive()=default;
Transfer ProjectionArchive::advance(const QString &source,const QString &root,const Json &profiles,
                                    const std::atomic_bool *cancel) {
    if (!state_) state_=std::make_unique<State>();
    try {
        state_->process(source,root,profiles,cancel);
        const auto status=state_->result;
        if (status.sealed) state_.reset();
        return status;
    } catch (const QString &error) {
        auto status=state_->result;
        status.error=error;
        state_.reset();
        return status;
    }
}
} // namespace ct::station
