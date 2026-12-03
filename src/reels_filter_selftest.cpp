#include "reels_filter.h"

#include "models.h"
#include "sabr/sabr_session.h"
#include "yt.h"
#include "yt_innertube.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cstdio>


static_assert(nominalVideoHeight(1280, 720) == 720, "landscape 720p");
static_assert(nominalVideoHeight(720, 1280) == 720, "vertical 720p");
static_assert(nominalVideoHeight(1080, 1920) == 1080, "vertical 1080p");
static_assert(nominalVideoHeight(1080, 1080) == 1080, "square 1080p");
static_assert(nominalVideoHeight(0, 720) == 720, "missing width");
static_assert(nominalVideoHeight(720, 0) == 0, "missing height");

bool reelFilterSelfTest()
{
    bool ok = true;
    auto check = [&ok](bool cond, const char *what) {
        std::printf("  REELS %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ok = false;
    };
    check(Innertube::playerParamsSelfTest(),
          "playerParams solo se añade a /player cuando está presente");
    check(Innertube::shortsChannelBrowseSelfTest(),
          "la paginación Shorts es por canal y detecta cuando se agota");

    // --- the vertical thumbnail ---
    check(reels::thumbnailIsVertical(1080, 1920),
          "una miniatura 1080x1920 es vertical (un Short)");
    check(!reels::thumbnailIsVertical(1280, 720),
          "una miniatura 1280x720 NO es vertical");
    check(!reels::thumbnailIsVertical(640, 480),
          "una miniatura 640x480 (4:3) NO es vertical");
    check(!reels::thumbnailIsVertical(1080, 1080),
          "una miniatura cuadrada NO es vertical");
    check(!reels::thumbnailIsVertical(0, 0),
          "sin medidas no se descarta nada");

    // --- nominal resolution tier ---
    check(nominalVideoHeight(720, 1280) == 720,
          "nominalVideoHeight(720, 1280) == 720");
    check(nominalVideoHeight(1080, 1920) == 1080,
          "nominalVideoHeight(1080, 1920) == 1080");
    check(nominalVideoHeight(1280, 720) == 720,
          "nominalVideoHeight(1280, 720) == 720");

    // --- the list without the shorts ---
    auto video = [](const QString &id, int w, int h) {
        VideoInfo v;
        v.id = id;
        v.thumbWidth = w;
        v.thumbHeight = h;
        return v;
    };
    QVector<VideoInfo> list;
    list.append(video(QStringLiteral("normal1"), 1280, 720));
    list.append(video(QStringLiteral("short1"), 1080, 1920));
    list.append(video(QStringLiteral("normal2"), 320, 180));
    list.append(video(QStringLiteral("short2"), 1080, 1920));
    list.append(video(QStringLiteral("sinMedidas"), 0, 0));

    const QVector<VideoInfo> filtered = reels::withoutShorts(list);
    check(filtered.size() == 3, "los 2 reels quedan fuera de los 5");
    check(filtered.size() == 3 && filtered.at(0).id == QLatin1String("normal1"),
          "el primero que queda es el que estaba primero");
    check(filtered.size() == 3 && filtered.at(1).id == QLatin1String("normal2"),
          "el orden de los que quedan no se cambia");
    check(filtered.size() == 3 && filtered.at(2).id == QLatin1String("sinMedidas"),
          "un video sin medidas NO se descarta (no se descarta nada por ignorancia)");
    check(reels::withoutShorts(QVector<VideoInfo>()).isEmpty(),
          "una lista vacia queda vacia");

    // --- Channel Shorts tab parsing (shortsLockupViewModel + reelItemRenderer) ---
    const QByteArray shortsJson = R"JSON({
      "header": {
        "pageHeaderRenderer": {
          "content": {
            "pageHeaderViewModel": {
              "description": {
                "descriptionPreviewViewModel": {
                  "rendererContext": {
                    "commandContext": {
                      "onTap": {
                        "innertubeCommand": {
                          "showEngagementPanelEndpoint": {
                            "engagementPanel": {
                              "continuationCommand": { "token": "BOGUS_ABOUT_TOKEN" }
                            }
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          }
        }
      },
      "contents": {
        "twoColumnBrowseResultsRenderer": {
          "tabs": [
            {
              "tabRenderer": {
                "content": {
                  "richGridRenderer": {
                    "header": {
                      "chipBarViewModel": {
                        "chips": [
                          {
                            "chipViewModel": {
                              "tapCommand": {
                                "innertubeCommand": {
                                  "continuationCommand": { "token": "BOGUS_CHIP_TOKEN" }
                                }
                              }
                            }
                          }
                        ]
                      }
                    },
                    "contents": [
                      {
                        "richItemRenderer": {
                          "content": {
                            "shortsLockupViewModel": {
                              "entityId": "shorts-shelf-item-K1hX54cdhA8",
                              "onTap": {
                                "innertubeCommand": {
                                  "reelWatchEndpoint": {
                                    "videoId": "K1hX54cdhA8",
                                    "playerParams": "8AEByAMkuAQ0ogYVAQMpuosU5_DFRDca3xFym_nEK3_zkAcC",
                                    "thumbnail": {
                                      "thumbnails": [
                                        { "url": "https://i.ytimg.com/vi/K1hX54cdhA8/frame0.jpg", "width": 1080, "height": 1920 }
                                      ]
                                    }
                                  }
                                }
                              },
                              "overlayMetadata": {
                                "primaryText": { "content": "Short Uno" },
                                "secondaryText": { "content": "50\u00a0M de visualizaciones" }
                              },
                              "thumbnailViewModel": {
                                "thumbnailViewModel": {
                                  "image": {
                                    "sources": [
                                      { "url": "https://i.ytimg.com/vi/K1hX54cdhA8/sardefault.jpg?sqp=abc", "width": 405, "height": 720 }
                                    ]
                                  }
                                }
                              }
                            }
                          }
                        }
                      },
                      {
                        "richItemRenderer": {
                          "content": {
                            "shortsLockupViewModel": {
                              "entityId": "shorts-shelf-item-MxRpi8BEN4Q",
                              "overlayMetadata": {
                                "primaryText": { "content": "Short Dos" },
                                "secondaryText": { "content": "12 mil visualizaciones" }
                              },
                              "thumbnailViewModel": {
                                "thumbnailViewModel": {
                                  "image": {
                                    "sources": [
                                      { "url": "https://i.ytimg.com/vi/MxRpi8BEN4Q/sardefault.jpg", "width": 405, "height": 608 }
                                    ]
                                  }
                                }
                              }
                            }
                          }
                        }
                      },
                      {
                        "richItemRenderer": {
                          "content": {
                            "shortsLockupViewModel": {
                              "entityId": "shorts-shelf-item-K1hX54cdhA8",
                              "overlayMetadata": {
                                "primaryText": { "content": "Duplicado" }
                              }
                            }
                          }
                        }
                      },
                      {
                        "reelItemRenderer": {
                          "videoId": "dnbLdUyozKM",
                          "headline": { "simpleText": "Short Tres" },
                          "viewCountText": { "simpleText": "14\u00a0K visualizaciones" },
                          "thumbnail": {
                            "thumbnails": [
                              { "url": "https://i.ytimg.com/vi/dnbLdUyozKM/frame0.jpg", "width": 1080, "height": 1920 }
                            ]
                          }
                        }
                      }
                    ]
                  }
                }
              }
            }
          ]
        }
      }
    })JSON";

    const QJsonObject shortsRoot = QJsonDocument::fromJson(shortsJson).object();
    Innertube inn;
    const QVector<VideoInfo> parsedShorts = inn.collectWebShorts(shortsRoot, 25);
    check(parsedShorts.size() == 3,
          "collectWebShorts extrae los 3 Shorts unicos (lockup + fallback + reelItem)");
    if (parsedShorts.size() == 3) {
        check(parsedShorts.at(0).id == QLatin1String("K1hX54cdhA8")
                  && parsedShorts.at(0).title == QLatin1String("Short Uno")
                  && parsedShorts.at(0).viewCount == 50000000
                   && parsedShorts.at(0).thumbnailUrl
                         == QLatin1String("https://i.ytimg.com/vi/K1hX54cdhA8/frame0.jpg")
                   && parsedShorts.at(0).isShort
                   && parsedShorts.at(0).playerParams
                          == QLatin1String("8AEByAMkuAQ0ogYVAQMpuosU5_DFRDca3xFym_nEK3_zkAcC"),
              "Short 1: id, titulo, 50M vistas, frame0.jpg, playerParams e isShort=true");
        check(parsedShorts.at(1).id == QLatin1String("MxRpi8BEN4Q")
                  && parsedShorts.at(1).viewCount == 12000
                  && parsedShorts.at(1).thumbnailUrl
                         == QLatin1String("https://i.ytimg.com/vi/MxRpi8BEN4Q/sardefault.jpg")
                  && parsedShorts.at(1).isShort,
              "Short 2: fallback entityId, 12 mil = 12000 (no 12M) y thumbnailViewModel anidado");
        check(parsedShorts.at(2).id == QLatin1String("dnbLdUyozKM")
                  && parsedShorts.at(2).viewCount == 14000
                  && parsedShorts.at(2).isShort,
              "Short 3: reelItemRenderer fallback con 14K vistas");
    }
    check(inn.collectWebShorts(shortsRoot, 2).size() == 2,
          "collectWebShorts respeta maxCount");

    // Normal lockup/search parser must STILL skip Shorts.
    check(inn.collectWebLockups(shortsRoot, 25).isEmpty(),
          "collectWebLockups sigue excluyendo shortsLockupViewModel");
    QString searchCont;
    check(inn.parseSearchBrowse(shortsRoot, 25, &searchCont).isEmpty(),
          "parseSearchBrowse sigue excluyendo Shorts");

    // Continuation token must ignore header/chipBar/engagementPanel when no real page exists.
    check(Innertube::firstContinuationToken(shortsRoot).isEmpty(),
          "firstContinuationToken ignora chipBarViewModel y showEngagementPanelEndpoint");

    // When a real continuationItemRenderer exists in richGridRenderer.contents, it wins.
    const QByteArray shortsWithContJson = R"JSON({
      "contents": {
        "twoColumnBrowseResultsRenderer": {
          "tabs": [
            {
              "tabRenderer": {
                "content": {
                  "richGridRenderer": {
                    "header": {
                      "chipBarViewModel": {
                        "chips": [
                          { "chipViewModel": { "tapCommand": { "innertubeCommand": { "continuationCommand": { "token": "BOGUS_CHIP" } } } } }
                        ]
                      }
                    },
                    "contents": [
                      { "continuationItemRenderer": { "continuationEndpoint": { "continuationCommand": { "token": "REAL_NEXT_PAGE" } } } }
                    ]
                  }
                }
              }
            }
          ]
        }
      }
    })JSON";
    const QJsonObject contRoot = QJsonDocument::fromJson(shortsWithContJson).object();
    check(Innertube::firstContinuationToken(contRoot) == QLatin1String("REAL_NEXT_PAGE"),
          "firstContinuationToken devuelve el token real de paginacion");

    // --- Vertical Short quality selection (HLS, Edge, AV1, SABR) ---
    Yt yt;
    yt.setCodecProfile(Yt::CodecProfile::Modern);

    const QByteArray shortMaster =
        "#EXTM3U\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"234\",NAME=\"Original\",DEFAULT=YES,URI=\"https://x/a\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=494641,CODECS=\"avc1.4D401E,mp4a.40.2\",RESOLUTION=360x640,AUDIO=\"234\"\n"
        "https://x/360\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1286395,CODECS=\"avc1.4D401F,mp4a.40.2\",RESOLUTION=720x1280,AUDIO=\"234\"\n"
        "https://x/720\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2728586,CODECS=\"avc1.640028,mp4a.40.2\",RESOLUTION=1080x1920,AUDIO=\"234\"\n"
        "https://x/1080\n";
    const QString masterPath =
        yt.buildFilteredMaster(QStringLiteral("shortTestId"), shortMaster, 720);
    QByteArray filteredMaster;
    if (!masterPath.isEmpty()) {
        QFile mf(masterPath);
        if (mf.open(QIODevice::ReadOnly))
            filteredMaster = mf.readAll();
        QFile::remove(masterPath);
    }
    check(filteredMaster.contains("RESOLUTION=720x1280")
              && filteredMaster.contains("https://x/720"),
          "buildFilteredMaster con tope 720 elige 720x1280 (no cae a 360x640)");

    auto mkFmt = [](const char *mime, int w, int h, const char *url) {
        QJsonObject f;
        f.insert(QStringLiteral("mimeType"), QString::fromLatin1(mime));
        f.insert(QStringLiteral("width"), w);
        f.insert(QStringLiteral("height"), h);
        f.insert(QStringLiteral("itag"), w);
        f.insert(QStringLiteral("url"), QString::fromLatin1(url));
        QJsonObject init;
        init.insert(QStringLiteral("start"), QStringLiteral("0"));
        init.insert(QStringLiteral("end"), QStringLiteral("699"));
        f.insert(QStringLiteral("initRange"), init);
        return f;
    };
    QJsonArray shortFormats;
    shortFormats.append(mkFmt("video/mp4; codecs=\"avc1.4D401E\"", 360, 640,
                              "https://rr1---sn-test.googlevideo.com/videoplayback?clen=1000000&dur=30.0"));
    shortFormats.append(mkFmt("video/mp4; codecs=\"avc1.4D401F\"", 720, 1280,
                              "https://rr1---sn-test.googlevideo.com/videoplayback?clen=2000000&dur=30.0"));
    shortFormats.append(mkFmt("video/mp4; codecs=\"av01.0.08M.08\"", 720, 1280,
                              "https://rr1---sn-test.googlevideo.com/videoplayback?clen=1500000&dur=30.0"));
    shortFormats.append(mkFmt("video/mp4; codecs=\"av01.0.09M.08\"", 1080, 1920,
                              "https://rr1---sn-test.googlevideo.com/videoplayback?clen=3000000&dur=30.0"));
    QJsonObject aud;
    aud.insert(QStringLiteral("mimeType"), QStringLiteral("audio/mp4; codecs=\"mp4a.40.2\""));
    aud.insert(QStringLiteral("itag"), 140);
    aud.insert(QStringLiteral("bitrate"), 128000);
    aud.insert(QStringLiteral("url"), QStringLiteral("https://x/audio"));
    shortFormats.append(aud);

    check(yt.edgeHeight(shortFormats, 720) == 720,
          "edgeHeight con tope 720 devuelve 720 para Short 720x1280");
    QString edgeAud;
    const QString edgeVid = yt.buildEdgeMaster(
        QStringLiteral("shortTestId"), shortFormats, 720, QString(), 30, &edgeAud);
    check(edgeVid.contains(QLatin1String("clen=1500000")) && !edgeAud.isEmpty(),
          "buildEdgeMaster con tope 720 elige el Short 720x1280");

    int av1H = 0;
    const QString av1Pl = Yt::av1HlsPlaylist(shortFormats, 720, &av1H);
    check(!av1Pl.isEmpty() && av1H == 720,
          "av1HlsPlaylist con tope 720 elige el Short AV1 720x1280");

    Innertube::HlsCacheEntry cacheEntry;
    cacheEntry.sabrUrl = QStringLiteral("https://rr1---sn-test.googlevideo.com/videoplayback");
    cacheEntry.ustreamerConfig = QStringLiteral("AQID");
    cacheEntry.clientIndex = 0;
    cacheEntry.durationSeconds = 30;
    yt.m_innertube.m_hlsCache.insert(QStringLiteral("shortTestId"), cacheEntry);
    sabr::SabrConfig sabrCfg;
    const bool sabrOk = yt.buildSabrConfig(
        QStringLiteral("shortTestId"), shortFormats, 720, &sabrCfg);
    check(sabrOk && sabrCfg.videoWidth == 720 && sabrCfg.videoHeight == 1280
              && nominalVideoHeight(sabrCfg.videoWidth, sabrCfg.videoHeight) == 720,
          "buildSabrConfig con tope 720 elige 720x1280 y conserva dimensiones reales");

    std::printf("REELS SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}
