package edu.tecsup.semaforoplus.core.service;

import edu.tecsup.semaforoplus.core.dto.CamDetectionDto;
import edu.tecsup.semaforoplus.core.dto.TrafficControlDto;
import edu.tecsup.semaforoplus.core.model.TrafficCycleEntity;
import edu.tecsup.semaforoplus.core.repository.TrafficCycleRepository;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.springframework.beans.factory.annotation.Value;
import org.springframework.scheduling.annotation.Scheduled;
import org.springframework.stereotype.Service;
import org.springframework.web.client.RestClient;

import java.time.Instant;

@Service
public class AdaptiveTrafficEngineService {
    private static final Logger log = LoggerFactory.getLogger(AdaptiveTrafficEngineService.class);
    private static final int MIN_GREEN = 15;
    private static final int MAX_GREEN = 60;
    private static final int YELLOW_SECONDS = 3;
    private static final int ALL_RED_SECONDS = 2;
    private static final int EMERGENCY_GREEN = 45;
    private static final double PRIORITY_LOAD_MARGIN = 0.5;

    private final TrafficCycleRepository cycleRepository;
    private final RestClient restClient;

    @Value("${iot-gateway.url:http://localhost:8081}")
    private String iotGatewayUrl;

    private volatile String mode = "ADAPTATIVO";
    private volatile String currentPhase = "FASE_1_VERDE";
    private volatile int phaseRemaining = 25;
    private volatile int sem1GreenAllocated = 25;
    private volatile int sem2GreenAllocated = 20;

    private volatile int fixedSem1Green = 25;
    private volatile int fixedSem2Green = 25;
    private volatile int manualSem1Seconds = 25;
    private volatile int manualSem2Seconds = 25;
    private volatile int customYellowSeconds = YELLOW_SECONDS;
    private volatile int customAllRedSeconds = ALL_RED_SECONDS;
    private volatile String manualSem1State = "GREEN";
    private volatile String manualSem2State = "RED";

    private volatile int cam1Vehicles = 0;
    private volatile int cam2Vehicles = 0;
    private volatile double cam1Load = 0.0;
    private volatile double cam2Load = 0.0;

    private volatile boolean emergencyActive = false;
    private volatile String emergencyCamId = null;

    public AdaptiveTrafficEngineService(TrafficCycleRepository cycleRepository, RestClient restClient) {
        this.cycleRepository = cycleRepository;
        this.restClient = restClient;
    }

    public synchronized void onDetection(CamDetectionDto dto) {
        int autos = dto.autos() != null ? dto.autos() : 0;
        int combis = dto.combis() != null ? dto.combis() : 0;
        int emerg = dto.unidadesEmergencia() != null ? dto.unidadesEmergencia() : 0;
        int total = autos + combis;
        double load = autos * 1.0 + combis * 2.2;

        if ("CAM-01".equals(dto.camId())) {
            cam1Vehicles = total;
            cam1Load = load;
        } else if ("CAM-02".equals(dto.camId())) {
            cam2Vehicles = total;
            cam2Load = load;
        }

        if (emerg > 0 && !emergencyActive) {
            triggerEmergency(dto.camId());
            return;
        }

        if ("ADAPTATIVO".equals(mode) && !emergencyActive && total > 0) {
            // Si el carril que está en rojo tiene más carga que el que está en verde,
            // se le da prioridad. No se salta directo a verde: se inicia el apagado
            // seguro (ámbar -> todo rojo -> verde prioritario) para no violar la
            // secuencia de seguridad del cruce.
            boolean cam2HasPriority = "CAM-02".equals(dto.camId())
                    && "FASE_1_VERDE".equals(currentPhase)
                    && cam2Load > cam1Load + PRIORITY_LOAD_MARGIN;
            boolean cam1HasPriority = "CAM-01".equals(dto.camId())
                    && "FASE_2_VERDE".equals(currentPhase)
                    && cam1Load > cam2Load + PRIORITY_LOAD_MARGIN;

            if (cam2HasPriority || cam1HasPriority) {
                currentPhase = cam2HasPriority ? "FASE_1_AMBAR" : "FASE_2_AMBAR";
                phaseRemaining = activeYellowSeconds();
                saveCycle();
                pushControlToGateway(buildControlPayload());
            }
        }
    }

    public synchronized void triggerEmergency(String camId) {
        emergencyActive = true;
        emergencyCamId = camId;
        if ("CAM-01".equals(camId)) {
            currentPhase = "FASE_1_VERDE";
            phaseRemaining = EMERGENCY_GREEN;
            sem1GreenAllocated = EMERGENCY_GREEN;
        } else {
            currentPhase = "FASE_2_VERDE";
            phaseRemaining = EMERGENCY_GREEN;
            sem2GreenAllocated = EMERGENCY_GREEN;
        }
        saveCycle();
    }

    public synchronized void resetEmergency() {
        emergencyActive = false;
        emergencyCamId = null;
    }

    public synchronized void setMode(String newMode) {
        if (newMode == null) return;
        String upper = newMode.trim().toUpperCase();
        if (!"ADAPTATIVO".equals(upper) && !"FIJO".equals(upper) && !"MANUAL".equals(upper)) {
            return;
        }
        String prev = this.mode;
        this.mode = upper;
        if ("MANUAL".equals(upper)) {
            this.currentPhase = "MANUAL";
            this.sem1GreenAllocated = manualSem1Seconds;
            this.sem2GreenAllocated = manualSem2Seconds;
        } else {
            if ("FIJO".equals(upper)) {
                this.sem1GreenAllocated = fixedSem1Green;
                this.sem2GreenAllocated = fixedSem2Green;
            }
            if ("MANUAL".equals(prev)) {
                this.currentPhase = "FASE_1_VERDE";
                this.phaseRemaining = this.sem1GreenAllocated;
            }
        }
        pushControlToGateway(buildControlPayload());
    }

    public synchronized void setManualColors(String sem1, String sem2) {
        this.mode = "MANUAL";
        this.currentPhase = "MANUAL";
        this.emergencyActive = false;
        this.emergencyCamId = null;
        if (isValidColor(sem1)) {
            this.manualSem1State = sem1.trim().toUpperCase();
        }
        if (isValidColor(sem2)) {
            this.manualSem2State = sem2.trim().toUpperCase();
        }
        this.sem1GreenAllocated = manualSem1Seconds;
        this.sem2GreenAllocated = manualSem2Seconds;
        pushControlToGateway(buildControlPayload());
    }

    public synchronized void setTimings(String targetMode, Integer sem1Sec, Integer sem2Sec, Integer yellowSec, Integer allRedSec) {
        String target = targetMode != null ? targetMode.trim().toUpperCase() : this.mode;
        int s1 = sem1Sec != null ? Math.max(5, Math.min(120, sem1Sec)) : ("MANUAL".equals(target) ? manualSem1Seconds : fixedSem1Green);
        int s2 = sem2Sec != null ? Math.max(5, Math.min(120, sem2Sec)) : ("MANUAL".equals(target) ? manualSem2Seconds : fixedSem2Green);
        if (yellowSec != null) {
            this.customYellowSeconds = Math.max(1, Math.min(30, yellowSec));
        }
        if (allRedSec != null) {
            this.customAllRedSeconds = Math.max(1, Math.min(30, allRedSec));
        }

        if ("MANUAL".equals(target)) {
            this.manualSem1Seconds = s1;
            this.manualSem2Seconds = s2;
            if ("MANUAL".equals(this.mode)) {
                this.sem1GreenAllocated = s1;
                this.sem2GreenAllocated = s2;
            }
        } else {
            this.fixedSem1Green = s1;
            this.fixedSem2Green = s2;
            if ("FIJO".equals(this.mode)) {
                this.sem1GreenAllocated = s1;
                this.sem2GreenAllocated = s2;
                if ("FASE_1_VERDE".equals(this.currentPhase)) {
                    this.phaseRemaining = Math.min(this.phaseRemaining, s1);
                } else if ("FASE_2_VERDE".equals(this.currentPhase)) {
                    this.phaseRemaining = Math.min(this.phaseRemaining, s2);
                }
            }
        }
        pushControlToGateway(buildControlPayload());
    }

    public java.util.Map<String, Object> getConfig() {
        java.util.Map<String, Object> map = new java.util.LinkedHashMap<>();
        map.put("mode", mode);
        map.put("fixedSem1Green", fixedSem1Green);
        map.put("fixedSem2Green", fixedSem2Green);
        map.put("manualSem1Seconds", manualSem1Seconds);
        map.put("manualSem2Seconds", manualSem2Seconds);
        map.put("yellowSeconds", customYellowSeconds);
        map.put("allRedSeconds", customAllRedSeconds);
        map.put("manualSem1State", manualSem1State);
        map.put("manualSem2State", manualSem2State);
        return map;
    }

    private boolean isValidColor(String color) {
        if (color == null) return false;
        String c = color.trim().toUpperCase();
        return "GREEN".equals(c) || "YELLOW".equals(c) || "RED".equals(c);
    }

    public String getMode() {
        return mode;
    }

    @Scheduled(fixedRate = 1000)
    public synchronized void tick() {
        if (!"MANUAL".equals(mode) || emergencyActive) {
            if (phaseRemaining > 0) {
                phaseRemaining--;
            }
            if (phaseRemaining <= 0) {
                advancePhase();
            }
        }

        TrafficControlDto control = buildControlPayload();
        pushControlToGateway(control);
    }

    private int activeYellowSeconds() {
        return "ADAPTATIVO".equals(mode) ? YELLOW_SECONDS : customYellowSeconds;
    }

    private int activeAllRedSeconds() {
        return "ADAPTATIVO".equals(mode) ? ALL_RED_SECONDS : customAllRedSeconds;
    }

    private void advancePhase() {
        int ySec = activeYellowSeconds();
        int rSec = activeAllRedSeconds();
        switch (currentPhase) {
            case "FASE_1_VERDE" -> {
                currentPhase = "FASE_1_AMBAR";
                phaseRemaining = ySec;
            }
            case "FASE_1_AMBAR" -> {
                currentPhase = "SEGURIDAD_TODO_ROJO_1";
                phaseRemaining = rSec;
            }
            case "SEGURIDAD_TODO_ROJO_1" -> {
                sem2GreenAllocated = "FIJO".equals(mode) ? fixedSem2Green : calculateGreenTime(cam2Load);
                currentPhase = "FASE_2_VERDE";
                phaseRemaining = sem2GreenAllocated;
                emergencyActive = false;
                emergencyCamId = null;
                saveCycle();
            }
            case "FASE_2_VERDE" -> {
                currentPhase = "FASE_2_AMBAR";
                phaseRemaining = ySec;
            }
            case "FASE_2_AMBAR" -> {
                currentPhase = "SEGURIDAD_TODO_ROJO_2";
                phaseRemaining = rSec;
            }
            default -> {
                sem1GreenAllocated = "FIJO".equals(mode) ? fixedSem1Green : calculateGreenTime(cam1Load);
                currentPhase = "FASE_1_VERDE";
                phaseRemaining = sem1GreenAllocated;
                emergencyActive = false;
                emergencyCamId = null;
                saveCycle();
            }
        }
    }

    private int calculateGreenTime(double weightedLoad) {
        if ("FIJO".equals(mode)) {
            return fixedSem1Green;
        }
        int computed = (int) Math.round(MIN_GREEN + weightedLoad * 2.5);
        return Math.max(MIN_GREEN, Math.min(MAX_GREEN, computed));
    }

    private TrafficControlDto buildControlPayload() {
        int ySec = activeYellowSeconds();
        int rSec = activeAllRedSeconds();

        if ("MANUAL".equals(mode) && !emergencyActive) {
            int mRem1 = "YELLOW".equals(manualSem1State) ? ySec : ("RED".equals(manualSem1State) ? rSec : manualSem1Seconds);
            int mRem2 = "YELLOW".equals(manualSem2State) ? ySec : ("RED".equals(manualSem2State) ? rSec : manualSem2Seconds);
            return new TrafficControlDto(
                    "MANUAL",
                    manualSem1State,
                    manualSem2State,
                    mRem1,
                    mRem2,
                    manualSem1Seconds,
                    manualSem2Seconds,
                    ySec,
                    rSec,
                    "MANUAL",
                    false,
                    null
            );
        }

        String s1 = "RED";
        String s2 = "RED";
        int r1 = phaseRemaining + ySec + rSec;
        int r2 = phaseRemaining + ySec + rSec;

        switch (currentPhase) {
            case "FASE_1_VERDE" -> {
                s1 = "GREEN";
                s2 = "RED";
                r1 = phaseRemaining;
                r2 = phaseRemaining + ySec + rSec;
            }
            case "FASE_1_AMBAR" -> {
                s1 = "YELLOW";
                s2 = "RED";
                r1 = phaseRemaining;
                r2 = phaseRemaining + rSec;
            }
            case "SEGURIDAD_TODO_ROJO_1" -> {
                s1 = "RED";
                s2 = "RED";
                r1 = phaseRemaining + sem2GreenAllocated + ySec + rSec;
                r2 = phaseRemaining;
            }
            case "FASE_2_VERDE" -> {
                s1 = "RED";
                s2 = "GREEN";
                r1 = phaseRemaining + ySec + rSec;
                r2 = phaseRemaining;
            }
            case "FASE_2_AMBAR" -> {
                s1 = "RED";
                s2 = "YELLOW";
                r1 = phaseRemaining + rSec;
                r2 = phaseRemaining;
            }
            case "SEGURIDAD_TODO_ROJO_2" -> {
                s1 = "RED";
                s2 = "RED";
                r1 = phaseRemaining;
                r2 = phaseRemaining + sem1GreenAllocated + ySec + rSec;
            }
        }

        return new TrafficControlDto(
                currentPhase,
                s1,
                s2,
                r1,
                r2,
                sem1GreenAllocated,
                sem2GreenAllocated,
                ySec,
                rSec,
                emergencyActive ? "EMERGENCIA" : mode,
                emergencyActive,
                emergencyCamId
        );
    }

    private void saveCycle() {
        try {
            TrafficControlDto dto = buildControlPayload();
            TrafficCycleEntity entity = new TrafficCycleEntity();
            entity.setIntersectionId("INT-01");
            entity.setPhase(dto.phase());
            entity.setSem1State(dto.sem1State());
            entity.setSem2State(dto.sem2State());
            entity.setSem1GreenSeconds(dto.sem1GreenAllocated());
            entity.setSem2GreenSeconds(dto.sem2GreenAllocated());
            entity.setCam1Vehicles(cam1Vehicles);
            entity.setCam2Vehicles(cam2Vehicles);
            entity.setEmergencyOverride(dto.emergencyActive());
            entity.setMode(dto.mode());
            entity.setTimestamp(Instant.now());
            cycleRepository.save(entity);
        } catch (Exception e) {
            log.debug("Failed to persist cycle: {}", e.getMessage());
        }
    }

    private void pushControlToGateway(TrafficControlDto payload) {
        try {
            restClient.post()
                    .uri(iotGatewayUrl + "/api/v1/iot/traffic-lights/control")
                    .body(payload)
                    .retrieve()
                    .toBodilessEntity();
        } catch (Exception e) {
            log.debug("iot-gateway-service unavailable: {}", e.getMessage());
        }
    }
}
