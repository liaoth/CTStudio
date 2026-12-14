#include "acquisition/AutoExposure.h"
#include "acquisition/CalibrationCatalog.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QTextStream>
#include <QtEndian>
#include <bit>
using namespace ct::acq;
int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);const auto args=app.arguments();QString error;bool ok=false;
    if(args.size()==3&&args[1]=="validate") {
        aeos::Profile p;ok=aeos::loadProfile(args[2],&p,&error);
        if(ok&&!p.simulationOnly)for(const auto &n:p.nodes){aeos::Reference ref;if(!aeos::loadReference(n.referenceFile,n.referenceCurrentMicroAmp,n.referenceSha256,&ref,&error)){ok=false;break;}}
    } else if(args.size()==4&&args[1]=="build")ok=aeos::buildProfile(args[2],args[3],&error);
    else if(args.size()==3&&args[1]=="simulation-template") {
        CalibrationCatalog catalog;catalog.initializeSimulationDefaults();const auto p=aeos::simulationProfile(catalog.pairProfile(PairId::P300_AREA));ok=aeos::saveProfile(args[2],p,&error);
    } else if(args.size()==9&&args[1]=="pack-reference") {
        // dark/flat: tightly packed float32 little-endian means; bad: one byte/pixel.
        bool wOk=false,hOk=false,iOk=false;aeos::Reference r;r.width=args[2].toInt(&wOk);r.height=args[3].toInt(&hOk);r.currentMicroAmp=args[4].toDouble(&iOk);
        const qint64 n=static_cast<qint64>(r.width)*r.height;
        if(wOk&&hOk&&iOk&&r.currentMicroAmp>0&&r.width>0&&r.height>0&&n<=32LL*1024*1024) {
            QFile dark(args[5]),flat(args[6]),bad(args[7]);
            if(dark.open(QIODevice::ReadOnly)&&flat.open(QIODevice::ReadOnly)&&bad.open(QIODevice::ReadOnly)&&dark.size()==n*4&&flat.size()==n*4&&bad.size()==n) {
                const auto d=dark.readAll(),f=flat.readAll(),b=bad.readAll();r.dark.resize(n);r.flat.resize(n);r.bad.resize(n);
                for(qint64 j=0;j<n;++j){r.dark[j]=std::bit_cast<float>(qFromLittleEndian<quint32>(d.constData()+j*4));r.flat[j]=std::bit_cast<float>(qFromLittleEndian<quint32>(f.constData()+j*4));r.bad[j]=static_cast<std::uint8_t>(b[j]);}
                ok=aeos::saveReference(args[8],r,&error);
                if(ok){QFile out(args[8]);if(out.open(QIODevice::ReadOnly))QTextStream(stdout)<<"SHA256 "<<QCryptographicHash::hash(out.readAll(),QCryptographicHash::Sha256).toHex()<<Qt::endl;}
            }else error="Input reference files have incorrect byte lengths or cannot be read.";
        }else error="Invalid dimensions/current.";
    }else error="Usage:\n  AeosProfileTool validate profile.json\n  AeosProfileTool build manifest.json profile.json\n  AeosProfileTool simulation-template output.json\n  AeosProfileTool pack-reference width height ref-uA dark.f32 flat.f32 bad.u8 output.aeosref";
    QTextStream(ok?stdout:stderr)<<(ok?QStringLiteral("OK（仅格式/模型验证，独立物理验收仍由工艺签发负责）"):error)<<Qt::endl;return ok?0:2;
}
