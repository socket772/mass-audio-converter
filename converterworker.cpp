#include "converterworker.h"
#include "ffmpegdeleters.h"
#include "utils.h"
#include <qdebug.h>
#include <qlogging.h>
#include <string>
#include <filesystem>

using namespace FFmpegUtils;

void ConverterWorker::run()
{
    while (true) {
        // Blocco dove accedo al file tramite mutex, cosi viene distrutto subito
        sharedMutex.lock();
        if (filesList.empty()) {
            sharedMutex.unlock();
            break;
        }

        // estrai un file dalla pila (LIFO)
        filePath = filesList.back();
        filesList.pop_back();
        // sblocco il lock
        sharedMutex.unlock();
        // preparo il nome del file di output
        std::filesystem::path p = filePath;
        filePathRenamed = p.replace_extension(outputFormat).string();

        // Avvio la conversione
        convert();

        emit progress(threadId, filePath);
    }
    qInfo() << threadId + "-> Finished";
}

int ConverterWorker::convert()
{
    // 0. GENERAZIONE PERCORSO DI OUTPUT
    // Sostituisce l'estensione del file originale con outputFormat (es. ".ogg" o "ogg").
    std::filesystem::path finalPath = std::filesystem::path(outputPath) / std::filesystem::path(filePath).filename();
    finalPath.replace_extension(outputFormat);
    filePathRenamed = finalPath.string();

    qInfo().noquote() << QString::fromStdString(threadId)
                             + " -> Percorso del nuovo file: "
                             + QString::fromStdString(filePathRenamed);

    // 1. APERTURA FILE DI INPUT
    AVFormatContext *rawInputCtx = nullptr;
    if (avformat_open_input(&rawInputCtx, filePath.c_str(), nullptr, nullptr) < 0) {
        qWarning().noquote() << QString::fromStdString(threadId)
        + " -> Impossibile aprire l'header: "
            + QString::fromStdString(filePath);
        return 1;
    }
    // Affida il puntatore grezzo allo smart pointer RAII per la chiusura automatica.
    InputFormatContextPtr inputContext(rawInputCtx);

    if (avformat_find_stream_info(inputContext.get(), nullptr) < 0) {
        qWarning().noquote() << QString::fromStdString(threadId)
        + " -> Impossibile leggere gli stream: "
            + QString::fromStdString(filePath);
        return 1; // RAII chiuderà automaticamente inputContext
    }

    qInfo().noquote() << QStringLiteral("%1 -> Nome: %2 | Desc: %3 | Num stream: %4")
                             .arg(QString::fromStdString(threadId))
                             .arg(inputContext->iformat->name)
                             .arg(inputContext->iformat->long_name)
                             .arg(inputContext->nb_streams);

    // 2. CREAZIONE CONTESTO DI OUTPUT
    // Deduce automaticamente formato/muxer e codec predefinito dall'estensione di filePathRenamed.
    AVFormatContext *rawOutputCtx = nullptr;
    if (avformat_alloc_output_context2(&rawOutputCtx, nullptr, nullptr, filePathRenamed.c_str()) < 0
        || !rawOutputCtx) {
        qWarning().noquote() << QString::fromStdString(threadId)
        + " -> Impossibile allocare l'output context";
        return 1;
    }
    OutputFormatContextPtr outputContext(rawOutputCtx);

    // Vettori paralleli RAII per gestire tutte le tracce audio presenti nel file
    std::unordered_map<int, size_t> streamMap; // Mappa: indice stream input -> indice nei vettori
    std::vector<int> outStreamIndices;         // Indice dello stream nel contenitore di output
    std::vector<CodecContextPtr> decoders;     // Contesti di decodifica
    std::vector<CodecContextPtr> encoders;     // Contesti di codifica
    std::vector<SwrContextPtr> resamplers;     // Convertitori formato/canali/sample-rate
    std::vector<AudioFifoPtr> fifos;           // Buffer FIFO per uniformare la dimensione dei frame
    std::vector<int64_t> nextPts;              // Contatore progressivo dei campioni inviati (PTS)

    // 3. CONFIGURAZIONE DI TUTTE LE TRACCE AUDIO
    for (int i = 0; i < static_cast<int>(inputContext->nb_streams); ++i) {
        AVStream *inStream = inputContext->streams[i];
        AVCodecParameters *codecPar = inStream->codecpar;

        // Ignora video, sottotitoli o altre tracce non audio
        if (codecPar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }

        // --- DECODER ---
        const AVCodec *decoder = avcodec_find_decoder(codecPar->codec_id);
        if (!decoder)
            continue;

        CodecContextPtr decCtx(avcodec_alloc_context3(decoder));
        if (!decCtx)
            continue;

        // Copia i parametri tecnici della traccia (frequenza, canali, extradata) nel decoder
        avcodec_parameters_to_context(decCtx.get(), codecPar);
        decCtx->time_base = inStream->time_base;

        if (avcodec_open2(decCtx.get(), decoder, nullptr) < 0)
            continue;

        // --- ENCODER ---
        const AVCodec *encoder = avcodec_find_encoder(outputContext->oformat->audio_codec);
        if (!encoder)
            continue;

        // Crea la traccia corrispondente nel contenitore di output
        AVStream *outStream = avformat_new_stream(outputContext.get(), nullptr);
        if (!outStream)
            continue;

        CodecContextPtr encCtx(avcodec_alloc_context3(encoder));
        if (!encCtx)
            continue;

        // Mantiene frequenza di campionamento e disposizione canali della sorgente
        encCtx->sample_rate = decCtx->sample_rate;
        av_channel_layout_copy(&encCtx->ch_layout, &decCtx->ch_layout);

        // API FFmpeg 7.0+: interroga l'encoder sui formati di campioni supportati
        const enum AVSampleFormat *supported_sample_fmts = nullptr;
        int num_sample_fmts = 0;
        avcodec_get_supported_config(nullptr,
                                     encoder,
                                     AV_CODEC_CONFIG_SAMPLE_FORMAT,
                                     0,
                                     (const void **) &supported_sample_fmts,
                                     &num_sample_fmts);

        encCtx->sample_fmt = (supported_sample_fmts && num_sample_fmts > 0)
                                 ? supported_sample_fmts[0]
                                 : AV_SAMPLE_FMT_FLTP;

        // Unità temporale dell'audio: 1 tick = 1 campione (1 / sample_rate)
        encCtx->time_base = (AVRational) {1, encCtx->sample_rate};
        outStream->time_base = encCtx->time_base;

        // Alcuni contenitori (MP4, M4A, MKV) richiedono gli extradata nell'header globale
        if (outputContext->oformat->flags & AVFMT_GLOBALHEADER) {
            encCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }

        if (avcodec_open2(encCtx.get(), encoder, nullptr) < 0)
            continue;

        // Trasferisce i parametri dell'encoder aperto nello stream di output
        avcodec_parameters_from_context(outStream->codecpar, encCtx.get());

        // --- RESAMPLER ---
        // Converte i campioni dal formato interno del decoder a quello richiesto dall'encoder
        SwrContext *rawSwr = nullptr;
        swr_alloc_set_opts2(&rawSwr,
                            &encCtx->ch_layout,
                            encCtx->sample_fmt,
                            encCtx->sample_rate,
                            &decCtx->ch_layout,
                            decCtx->sample_fmt,
                            decCtx->sample_rate,
                            0,
                            nullptr);

        SwrContextPtr swr(rawSwr);
        if (swr_init(swr.get()) < 0)
            continue;

        // --- BUFFER FIFO ---
        // Risolve la discrepanza tra dimensione frame del decoder (es. MP3 = 1152 campioni)
        // e dimensione frame richiesta dall'encoder (es. Vorbis/OGG = 64 campioni).
        AudioFifoPtr fifo(av_audio_fifo_alloc(encCtx->sample_fmt, encCtx->ch_layout.nb_channels, 1));
        if (!fifo)
            continue;

        // --- SALVATAGGIO E MAPPATURA RAII ---
        size_t trackIdx = decoders.size();
        streamMap[i] = trackIdx;
        outStreamIndices.push_back(outStream->index);
        decoders.push_back(std::move(decCtx));
        encoders.push_back(std::move(encCtx));
        resamplers.push_back(std::move(swr));
        fifos.push_back(std::move(fifo));
        nextPts.push_back(0);
    }

    if (decoders.empty()) {
        qWarning().noquote() << QString::fromStdString(threadId)
        + " -> Nessuna traccia audio convertibile trovata";
        return 1;
    }

    // 4. APERTURA FILE E SCRITTURA HEADER
    if (!(outputContext->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&outputContext->pb, filePathRenamed.c_str(), AVIO_FLAG_WRITE) < 0) {
            qWarning().noquote() << QString::fromStdString(threadId)
            + " -> Impossibile aprire il file di output: "
                + QString::fromStdString(filePathRenamed);
            return 1;
        }
    }

    if (avformat_write_header(outputContext.get(), nullptr) < 0) {
        qWarning().noquote() << QString::fromStdString(threadId)
        + " -> Impossibile scrivere l'header di output";
        return 1;
    }

    // 5. BUFFER E FRAME RAII RIUTILIZZABILI
    PacketPtr inPacket(av_packet_alloc());
    PacketPtr outPacket(av_packet_alloc());
    FramePtr decodedFrame(av_frame_alloc());
    FramePtr convertedFrame(av_frame_alloc());
    FramePtr outFrame(av_frame_alloc()); // Frame di dimensione esatta da inviare all'encoder

    // LOOP PRINCIPALE DI LETTURA E CONVERSIONE
    while (av_read_frame(inputContext.get(), inPacket.get()) >= 0) {
        auto it = streamMap.find(inPacket->stream_index);

        if (it != streamMap.end()) {
            size_t idx = it->second;
            AVCodecContext *decCtx = decoders[idx].get();
            AVCodecContext *encCtx = encoders[idx].get();
            SwrContext *swr = resamplers[idx].get();
            AVAudioFifo *fifo = fifos[idx].get();
            int outStreamIdx = outStreamIndices[idx];

            // Invia il pacchetto compresso al decoder
            if (avcodec_send_packet(decCtx, inPacket.get()) >= 0) {
                // Estrae tutti i frame decodificati disponibili
                while (avcodec_receive_frame(decCtx, decodedFrame.get()) >= 0) {
                    // Prepara il buffer temporaneo per il resampler
                    convertedFrame->nb_samples = decodedFrame->nb_samples;
                    convertedFrame->format = encCtx->sample_fmt;
                    av_channel_layout_copy(&convertedFrame->ch_layout, &encCtx->ch_layout);
                    convertedFrame->sample_rate = encCtx->sample_rate;
                    av_frame_get_buffer(convertedFrame.get(), 0);

                    // Converte i campioni nel formato dell'encoder
                    int convertedSamples = swr_convert(swr,
                                                       convertedFrame->data,
                                                       convertedFrame->nb_samples,
                                                       (const uint8_t **) decodedFrame->data,
                                                       decodedFrame->nb_samples);

                    // Accoda i campioni convertiti all'interno della FIFO
                    if (convertedSamples > 0) {
                        av_audio_fifo_realloc(fifo, av_audio_fifo_size(fifo) + convertedSamples);
                        av_audio_fifo_write(fifo, (void **) convertedFrame->data, convertedSamples);
                    }

                    // Rilascia i buffer dei frame temporanei per il prossimo giro
                    av_frame_unref(convertedFrame.get());
                    av_frame_unref(decodedFrame.get());

                    // Determina la dimensione richiesta dall'encoder.
                    // Se frame_size == 0 (es. WAV/PCM), l'encoder accetta qualsiasi dimensione.
                    int frameSize = encCtx->frame_size > 0 ? encCtx->frame_size : av_audio_fifo_size(fifo);

                    // Finché la FIFO contiene abbastanza campioni per riempire un frame completo,
                    // estrae esattamente 'frameSize' campioni e li comprime.
                    while (frameSize > 0 && av_audio_fifo_size(fifo) >= frameSize) {
                        outFrame->nb_samples = frameSize;
                        outFrame->format = encCtx->sample_fmt;
                        av_channel_layout_copy(&outFrame->ch_layout, &encCtx->ch_layout);
                        outFrame->sample_rate = encCtx->sample_rate;
                        av_frame_get_buffer(outFrame.get(), 0);

                        // Preleva 'frameSize' campioni dalla FIFO
                        av_audio_fifo_read(fifo, (void **) outFrame->data, frameSize);

                        // Assegna un PTS continuo e preciso basato sui campioni processati
                        outFrame->pts = nextPts[idx];
                        nextPts[idx] += frameSize;

                        // Codifica il frame e scrive i pacchetti compressi nel file di output
                        if (avcodec_send_frame(encCtx, outFrame.get()) >= 0) {
                            while (avcodec_receive_packet(encCtx, outPacket.get()) >= 0) {
                                outPacket->stream_index = outStreamIdx;
                                av_packet_rescale_ts(outPacket.get(),
                                                     encCtx->time_base,
                                                     outputContext->streams[outStreamIdx]->time_base);
                                av_interleaved_write_frame(outputContext.get(), outPacket.get());
                                av_packet_unref(outPacket.get());
                            }
                        }

                        // Resetta outFrame per la prossima iterazione del while
                        av_frame_unref(outFrame.get());
                    }
                }
            }
        }
        av_packet_unref(inPacket.get());
    }

    // 6. SVUOTAMENTO FIFO RESIDUE E FLUSH DEGLI ENCODER
    for (size_t idx = 0; idx < encoders.size(); ++idx) {
        AVAudioFifo *fifo = fifos[idx].get();
        AVCodecContext *encCtx = encoders[idx].get();
        int outStreamIdx = outStreamIndices[idx];

        // Se nella FIFO sono rimasti campioni (< frame_size), li invia come ultimo frame
        // (i codec accettano un numero inferiore di campioni solo sull'ultimo frame).
        int remaining = av_audio_fifo_size(fifo);
        if (remaining > 0) {
            outFrame->nb_samples = remaining;
            outFrame->format = encCtx->sample_fmt;
            av_channel_layout_copy(&outFrame->ch_layout, &encCtx->ch_layout);
            outFrame->sample_rate = encCtx->sample_rate;
            av_frame_get_buffer(outFrame.get(), 0);

            av_audio_fifo_read(fifo, (void **) outFrame->data, remaining);
            outFrame->pts = nextPts[idx];
            nextPts[idx] += remaining;

            if (avcodec_send_frame(encCtx, outFrame.get()) >= 0) {
                while (avcodec_receive_packet(encCtx, outPacket.get()) >= 0) {
                    outPacket->stream_index = outStreamIdx;
                    av_packet_rescale_ts(outPacket.get(),
                                         encCtx->time_base,
                                         outputContext->streams[outStreamIdx]->time_base);
                    av_interleaved_write_frame(outputContext.get(), outPacket.get());
                    av_packet_unref(outPacket.get());
                }
            }
            av_frame_unref(outFrame.get());
        }

        // Invia nullptr all'encoder per segnalare EOF e scaricare gli ultimi pacchetti bufferizzati
        avcodec_send_frame(encCtx, nullptr);
        while (avcodec_receive_packet(encCtx, outPacket.get()) >= 0) {
            outPacket->stream_index = outStreamIdx;
            av_packet_rescale_ts(outPacket.get(),
                                 encCtx->time_base,
                                 outputContext->streams[outStreamIdx]->time_base);
            av_interleaved_write_frame(outputContext.get(), outPacket.get());
            av_packet_unref(outPacket.get());
        }
    }

    // Scrive la chiusura del file (indici finali, durata)
    av_write_trailer(outputContext.get());

    qInfo().noquote() << QString::fromStdString(threadId)
                             + " -> Conversione completata con successo: "
                             + QString::fromStdString(filePathRenamed);

    return 0;
}
