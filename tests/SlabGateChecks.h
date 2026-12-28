#pragma once

#include <gtest/gtest.h>
#include <QDir>
#include <QFile>
#include <atomic>

// A four-slice CPU fixture with two slices per slab. Exercise the actual writer
// and compare the resumed output to the uninterrupted export, including headers.
namespace ct_test {
template<class Options, class Run>
void verifySlabGate(const Options &reference, Run run) {
    for (const auto stop : {false,true}) {
        Options candidate=reference;
        candidate.outputDir += stop ? "_canceled" : "_yielded";
        std::atomic_bool cancel{false};
        std::atomic_int polls{0};
        int resumes=0;
        const auto path=[&](const Options &o,int i) {
            return QDir(o.outputDir).filePath(QStringLiteral("slice_%1.tiff").arg(i,5,10,QLatin1Char('0')));
        };
        candidate.slabGate.pending=[&]{return ++polls==2;};
        candidate.slabGate.reacquire=[&] {
            ++resumes;
            EXPECT_TRUE(QFile::exists(path(candidate,0)));
            EXPECT_TRUE(QFile::exists(path(candidate,1)));
            EXPECT_FALSE(QFile::exists(path(candidate,2)));
            cancel=stop;
            return !stop;
        };
        const auto result=run(candidate,&cancel);
        EXPECT_EQ(resumes,1);
        EXPECT_EQ(result.canceled,stop);
        EXPECT_EQ(result.ok,!stop) << result.errorText.toStdString();
        EXPECT_EQ(result.slicesWritten,stop?2:4);
        if (stop) {
            EXPECT_FALSE(QFile::exists(path(candidate,2)));
            cancel=false;
            candidate.slabGate={};
            const auto resumed=run(candidate,&cancel);
            ASSERT_TRUE(resumed.ok) << resumed.errorText.toStdString();
            EXPECT_EQ(resumed.slicesSkipped,2);
            EXPECT_EQ(resumed.slicesWritten,2);
        }
        for (int i=0;i<4;++i) {
            QFile expected(path(reference,i)),actual(path(candidate,i));
            ASSERT_TRUE(expected.open(QIODevice::ReadOnly));
            ASSERT_TRUE(actual.open(QIODevice::ReadOnly));
            EXPECT_GT(expected.size(),0);
            EXPECT_TRUE(actual.readAll()==expected.readAll()) << "TIFF differs at slice " << i;
        }
    }
}
} // namespace ct_test
