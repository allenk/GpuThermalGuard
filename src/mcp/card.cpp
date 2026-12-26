#include "mcp/card.hpp"

#include <windows.h>

#include <nvml.h>

#include <array>
#include <format>
#include <type_traits>
#include <utility>

namespace gtg::mcp {
namespace {

class NvidiaCard final : public Card {
public:
    ~NvidiaCard() override {
        if (started_) (void)shutdown_();
        if (module_ != nullptr) FreeLibrary(module_);
    }

    // Why it cannot be read, or nothing.
    [[nodiscard]] std::string Open() {
        module_ = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module_ == nullptr) {
            const DWORD error = GetLastError();
            return error == ERROR_MOD_NOT_FOUND
                       ? "There is no NVIDIA driver on this machine."
                       : std::format("The NVIDIA driver's library could not be loaded (Win32 {}).",
                                     error);
        }
        const bool complete = Bind(init_, "nvmlInit_v2") && Bind(shutdown_, "nvmlShutdown") &&
                              Bind(count_, "nvmlDeviceGetCount_v2") &&
                              Bind(handle_, "nvmlDeviceGetHandleByIndex_v2") &&
                              Bind(power_, "nvmlDeviceGetPowerUsage");
        if (!complete) return "This NVIDIA driver is too old to be read.";
        (void)Bind(name_, "nvmlDeviceGetName");
        (void)Bind(limit_, "nvmlDeviceGetPowerManagementLimit");
        (void)Bind(default_, "nvmlDeviceGetPowerManagementDefaultLimit");
        (void)Bind(range_, "nvmlDeviceGetPowerManagementLimitConstraints");
        (void)Bind(temperature_, "nvmlDeviceGetTemperatureV");
        (void)Bind(old_temperature_, "nvmlDeviceGetTemperature");
        (void)Bind(load_, "nvmlDeviceGetUtilizationRates");
        (void)Bind(clock_, "nvmlDeviceGetClockInfo");
        (void)Bind(energy_, "nvmlDeviceGetTotalEnergyConsumption");
        // Drivers before R535 know it by its old name.
        if (!Bind(reasons_, "nvmlDeviceGetCurrentClocksEventReasons")) {
            (void)Bind(reasons_, "nvmlDeviceGetCurrentClocksThrottleReasons");
        }

        nvmlReturn_t result = init_();
        if (result != NVML_SUCCESS) return Problem(result);
        started_ = true;
        unsigned int count = 0;
        result = count_(&count);
        if (result != NVML_SUCCESS) return Problem(result);
        if (count == 0) return "There is no NVIDIA GPU on this machine.";
        result = handle_(0, &device_);
        return result == NVML_SUCCESS ? std::string() : Problem(result);
    }

    CardFacts Facts() override {
        CardFacts facts;
        std::array<char, NVML_DEVICE_NAME_V2_BUFFER_SIZE> name{};
        if (name_ &&
            name_(device_, name.data(), static_cast<unsigned int>(name.size())) == NVML_SUCCESS) {
            facts.name = name.data();
        }
        unsigned int minimum = 0;
        unsigned int maximum = 0;
        if (range_ && range_(device_, &minimum, &maximum) == NVML_SUCCESS) {
            facts.minimum_mw = minimum;
            facts.maximum_mw = maximum;
        }
        facts.default_mw = Number(default_);
        return facts;
    }

    CardReading Read() override {
        CardReading reading;
        reading.power_mw = Number(power_);
        reading.limit_mw = Number(limit_);
        reading.temperature_c = Temperature();
        reading.graphics_mhz = Clock(NVML_CLOCK_GRAPHICS);
        reading.memory_mhz = Clock(NVML_CLOCK_MEM);
        nvmlUtilization_t load{};
        if (load_ && load_(device_, &load) == NVML_SUCCESS) reading.load_percent = load.gpu;

        unsigned long long number = 0;
        if (reasons_ && reasons_(device_, &number) == NVML_SUCCESS) {
            const auto any = [&](const unsigned long long mask) {
                return (number & mask) != 0;
            };
            reading.held_down =
                CardReading::HeldDown{any(nvmlClocksEventReasonSwPowerCap),
                                      any(nvmlClocksEventReasonSwThermalSlowdown |
                                          nvmlClocksThrottleReasonHwThermalSlowdown),
                                      any(nvmlClocksThrottleReasonHwSlowdown |
                                          nvmlClocksThrottleReasonHwPowerBrakeSlowdown)};
        }
        return reading;
    }

    std::optional<std::uint64_t> Energy() override {
        unsigned long long millijoules = 0;
        if (!energy_ || energy_(device_, &millijoules) != NVML_SUCCESS) return std::nullopt;
        return millijoules;
    }

private:
    template <typename Function>
    [[nodiscard]] bool Bind(Function& function, const char* name) {
        function =
            reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module_, name)));
        return function != nullptr;
    }

    [[nodiscard]] static std::string Problem(const nvmlReturn_t result) {
        switch (result) {
            case NVML_ERROR_DRIVER_NOT_LOADED:
                return "The NVIDIA driver is not running.";
            case NVML_ERROR_NOT_FOUND:
                return "There is no NVIDIA GPU on this machine.";
            case NVML_ERROR_GPU_IS_LOST:
                return "The driver has lost the card; Windows needs a restart.";
            default:
                return std::format("The NVIDIA driver answered error {}.",
                                   static_cast<int>(result));
        }
    }

    [[nodiscard]] std::optional<unsigned int> Number(
        const decltype(&::nvmlDeviceGetPowerUsage) function) const {
        unsigned int value = 0;
        if (!function || function(device_, &value) != NVML_SUCCESS) return std::nullopt;
        return value;
    }

    [[nodiscard]] std::optional<unsigned int> Clock(const nvmlClockType_t type) const {
        unsigned int value = 0;
        if (!clock_ || clock_(device_, type, &value) != NVML_SUCCESS) return std::nullopt;
        return value;
    }

    [[nodiscard]] std::optional<int> Temperature() const {
        nvmlTemperature_t reading{};
        reading.version = nvmlTemperature_v1;
        reading.sensorType = NVML_TEMPERATURE_GPU;
        if (temperature_ && temperature_(device_, &reading) == NVML_SUCCESS) {
            return reading.temperature;
        }
        unsigned int value = 0;
        if (old_temperature_ &&
            old_temperature_(device_, NVML_TEMPERATURE_GPU, &value) == NVML_SUCCESS) {
            return static_cast<int>(value);
        }
        return std::nullopt;
    }

    HMODULE module_{};
    bool started_{};
    nvmlDevice_t device_{};

    decltype(&::nvmlInit_v2) init_{};
    decltype(&::nvmlShutdown) shutdown_{};
    decltype(&::nvmlDeviceGetCount_v2) count_{};
    decltype(&::nvmlDeviceGetHandleByIndex_v2) handle_{};
    decltype(&::nvmlDeviceGetName) name_{};
    decltype(&::nvmlDeviceGetPowerUsage) power_{};
    decltype(&::nvmlDeviceGetPowerManagementLimit) limit_{};
    decltype(&::nvmlDeviceGetPowerManagementDefaultLimit) default_{};
    decltype(&::nvmlDeviceGetPowerManagementLimitConstraints) range_{};
    decltype(&::nvmlDeviceGetTemperatureV) temperature_{};
    decltype(&::nvmlDeviceGetTemperature) old_temperature_{};
    decltype(&::nvmlDeviceGetUtilizationRates) load_{};
    decltype(&::nvmlDeviceGetClockInfo) clock_{};
    decltype(&::nvmlDeviceGetTotalEnergyConsumption) energy_{};
    decltype(&::nvmlDeviceGetCurrentClocksEventReasons) reasons_{};
};

}  // namespace

OpenedCard OpenNvidiaCard() {
    auto card = std::make_unique<NvidiaCard>();
    OpenedCard opened;
    opened.problem = card->Open();
    if (opened.problem.empty()) opened.card = std::move(card);
    return opened;
}

}  // namespace gtg::mcp
