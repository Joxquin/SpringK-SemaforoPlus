package edu.tecsup.semaforoplus.iot.dto;

public record TrafficControlPayload(
        String phase,
        String sem1State,
        String sem2State,
        int sem1Remaining,
        int sem2Remaining,
        int sem1GreenAllocated,
        int sem2GreenAllocated,
        Integer yellowSeconds,
        Integer allRedSeconds,
        String mode,
        boolean emergencyActive,
        String emergencyCamId
) {}
