#include "converterworker.h"
#include "ffmpegdeleters.h"
#include "utils.h"
#include <filesystem>
#include <qdebug.h>
#include <qlogging.h>
#include <string>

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
        inputFilePath = filesList.back();
        filesList.pop_back();
        // sblocco il lock
        sharedMutex.unlock();
        // preparo il nome del file di output
        std::filesystem::path p = inputFilePath;
        outputFilePath =
            outputFolderPath + p.replace_extension(outpuFileFormat).filename().string();

        // Avvio la conversione
        // convert();

        qInfo().noquote() << threadId + "-> Converted -> " + inputFilePath + " -> " +
                                 outputFilePath;

        emit progress(threadId, inputFilePath);
    }
    qInfo().noquote() << threadId + "-> Finished";
}

int ConverterWorker::convert() {}
