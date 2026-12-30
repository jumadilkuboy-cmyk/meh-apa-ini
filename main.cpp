#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>

std::string GetWritableLogPath() {
    // Prioritas 1: Folder Android/data milik Minecraft / LeviLauncher (selalu bisa ditulis tanpa izin ekstra)
    const char* candidates[] = {
        "/sdcard/Android/data/com.mojang.minecraftpe/files/levi_logcat.txt",
        "/sdcard/Download/levi_logcat.txt",
        "/data/local/tmp/levi_logcat.txt"
    };

    for (const char* path : candidates) {
        FILE* test = fopen(path, "a");
        if (test != nullptr) {
            fclose(test);
            return std::string(path);
        }
    }
    return "/sdcard/levi_logcat.txt";
}

void StartLogcatDump() {
    sleep(1); // Tunggu proses inisialisasi awal selesai
    std::string logPath = GetWritableLogPath();
    
    // Bersihkan buffer lama lalu rekam log proses ini secara real-time
    std::string clearCmd = "logcat -c";
    system(clearCmd.c_str());

    std::string dumpCmd = "logcat -v threadtime -f \"" + logPath + "\" *:V";
    system(dumpCmd.c_str());
}

__attribute__((constructor)) void InitMod() {
    std::thread(StartLogcatDump).detach();
}
